#include "ableton_core/als_parser.h"
#include "ableton_core/win32_raii.h"

#include <windows.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <cwctype>
#include <format>
#include <iterator>
#include <limits>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ableton_core {

namespace {

constexpr std::array<const wchar_t*, 12> kPitchClassNames = {
    L"C", L"C#", L"D", L"D#", L"E", L"F",
    L"F#", L"G", L"G#", L"A", L"A#", L"B"
};

bool IsCancelled(const std::atomic<bool>* flag) noexcept {
    return flag != nullptr && flag->load(std::memory_order_acquire);
}

std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    return out;
}

std::wstring ExtractFileName(std::wstring_view path) {
    const size_t slash = path.find_last_of(L"\\/");
    return (slash == std::wstring_view::npos) ? std::wstring(path) : std::wstring(path.substr(slash + 1));
}

std::wstring GetParentDir(std::wstring_view path) {
    const size_t slash = path.find_last_of(L"\\/");
    return (slash == std::wstring_view::npos) ? std::wstring{} : std::wstring(path.substr(0, slash));
}

std::wstring NormalizeWinSlashes(std::wstring path) {
    for (wchar_t& ch : path) {
        if (ch == L'/') {
            ch = L'\\';
        }
    }
    return path;
}

bool FileExistsNoLock(std::wstring_view path) noexcept {
    if (path.empty()) {
        return false;
    }
    std::wstring copy(path);
    const DWORD attrs = ::GetFileAttributesW(copy.c_str());
    return (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

std::wstring ResolvePathRelative(std::wstring_view baseDir, std::wstring_view relPath) {
    if (baseDir.empty() || relPath.empty()) {
        return {};
    }
    std::wstring combined(baseDir);
    if (!combined.empty() && combined.back() != L'\\' && combined.back() != L'/') {
        combined.push_back(L'\\');
    }
    combined += NormalizeWinSlashes(std::wstring(relPath));

    wchar_t fullBuf[MAX_PATH * 2]{};
    const DWORD len = ::GetFullPathNameW(combined.c_str(), static_cast<DWORD>(std::size(fullBuf)), fullBuf, nullptr);
    if (len > 0 && len < std::size(fullBuf)) {
        return std::wstring(fullBuf, len);
    }
    return combined;
}

std::string DecodeXmlEntities(std::string_view src) {
    std::string out;
    out.reserve(src.size());
    for (size_t i = 0; i < src.size(); ++i) {
        if (src[i] == '&') {
            const size_t semi = src.find(';', i + 1);
            if (semi != std::string_view::npos && semi - i <= 10) {
                const std::string_view entity = src.substr(i + 1, semi - i - 1);
                if (entity == "amp") { out.push_back('&'); i = semi; continue; }
                if (entity == "lt") { out.push_back('<'); i = semi; continue; }
                if (entity == "gt") { out.push_back('>'); i = semi; continue; }
                if (entity == "quot") { out.push_back('"'); i = semi; continue; }
                if (entity == "apos") { out.push_back('\''); i = semi; continue; }
                if (entity.size() > 1 && entity[0] == '#') {
                    char* endPtr = nullptr;
                    long code = 0;
                    std::string numStr(entity.substr(1));
                    if (!numStr.empty() && (numStr[0] == 'x' || numStr[0] == 'X')) {
                        code = std::strtol(numStr.c_str() + 1, &endPtr, 16);
                    } else {
                        code = std::strtol(numStr.c_str(), &endPtr, 10);
                    }
                    if (code > 0 && code < 128) {
                        out.push_back(static_cast<char>(code));
                        i = semi;
                        continue;
                    }
                }
            }
        }
        out.push_back(src[i]);
    }
    return out;
}

// Extracts attribute value `attr="VALUE"` from an XML tag substring.
std::string GetXmlAttribute(std::string_view tagContent, std::string_view attrName) {
    size_t pos = 0;
    while (pos < tagContent.size()) {
        const size_t found = tagContent.find(attrName, pos);
        if (found == std::string_view::npos) {
            return {};
        }
        // Ensure attribute name starts on whitespace boundary.
        if (found > 0 && !std::isspace(static_cast<unsigned char>(tagContent[found - 1]))) {
            pos = found + attrName.size();
            continue;
        }
        size_t after = found + attrName.size();
        while (after < tagContent.size() && std::isspace(static_cast<unsigned char>(tagContent[after]))) {
            ++after;
        }
        if (after >= tagContent.size() || tagContent[after] != '=') {
            pos = after;
            continue;
        }
        ++after;
        while (after < tagContent.size() && std::isspace(static_cast<unsigned char>(tagContent[after]))) {
            ++after;
        }
        if (after >= tagContent.size() || (tagContent[after] != '"' && tagContent[after] != '\'')) {
            pos = after;
            continue;
        }
        const char quote = tagContent[after++];
        const size_t closeQ = tagContent.find(quote, after);
        if (closeQ == std::string_view::npos) {
            return {};
        }
        return DecodeXmlEntities(tagContent.substr(after, closeQ - after));
    }
    return {};
}

std::string ExtractChildValueAttr(std::string_view block, std::string_view tagName) {
    const std::string openToken = "<" + std::string(tagName);
    size_t pos = 0;
    while (pos < block.size()) {
        const size_t found = block.find(openToken, pos);
        if (found == std::string_view::npos) {
            return {};
        }
        const size_t afterName = found + openToken.size();
        if (afterName < block.size() &&
            !std::isspace(static_cast<unsigned char>(block[afterName])) &&
            block[afterName] != '>' && block[afterName] != '/') {
            pos = afterName;
            continue;
        }
        const size_t closeGt = block.find('>', afterName);
        if (closeGt == std::string_view::npos) {
            return {};
        }
        const std::string_view tagAttrs = block.substr(afterName, closeGt - afterName);
        std::string val = GetXmlAttribute(tagAttrs, "Value");
        if (!val.empty()) {
            return val;
        }
        pos = closeGt + 1;
    }
    return {};
}

bool InflateGzip(
    const std::vector<std::byte>& compressed,
    std::string& outXml,
    uint64_t maxDecompressedBytes,
    const std::atomic<bool>* cancelFlag,
    std::wstring& outError) {
    if (compressed.size() >= 2 &&
        static_cast<unsigned char>(compressed[0]) == '<' &&
        (static_cast<unsigned char>(compressed[1]) == '?' || static_cast<unsigned char>(compressed[1]) == 'A')) {
        // Already plain uncompressed XML.
        outXml.assign(reinterpret_cast<const char*>(compressed.data()), compressed.size());
        return true;
    }

    z_stream zs{};
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<std::byte*>(compressed.data()));
    zs.avail_in = static_cast<uInt>(std::min<size_t>(compressed.size(), std::numeric_limits<uInt>::max()));

    if (::inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) {
        outError = L"Failed to initialize zlib gzip decoder.";
        return false;
    }

    std::array<char, 65536> chunk{};
    int ret = Z_OK;
    outXml.clear();
    outXml.reserve(std::min<uint64_t>(compressed.size() * 6ULL, maxDecompressedBytes));

    while (ret == Z_OK) {
        if (IsCancelled(cancelFlag)) {
            ::inflateEnd(&zs);
            return false;
        }

        zs.next_out = reinterpret_cast<Bytef*>(chunk.data());
        zs.avail_out = static_cast<uInt>(chunk.size());
        ret = ::inflate(&zs, Z_NO_FLUSH);

        const size_t produced = chunk.size() - zs.avail_out;
        if (produced > 0) {
            if (outXml.size() + produced > maxDecompressedBytes) {
                ::inflateEnd(&zs);
                outError = L"Decompressed .als XML exceeds safety limit.";
                return false;
            }
            outXml.append(chunk.data(), produced);
        }
    }

    ::inflateEnd(&zs);

    if (ret != Z_STREAM_END) {
        outError = L"Corrupt or non-gzip .als project file.";
        return false;
    }

    return true;
}

void ParseLiveVersion(std::string_view xml, AlsProjectInfo& info) {
    const size_t start = xml.find("<Ableton ");
    if (start == std::string_view::npos) {
        return;
    }
    const size_t end = xml.find('>', start);
    if (end == std::string_view::npos) {
        return;
    }
    const std::string_view attrs = xml.substr(start + 8, end - (start + 8));
    std::string creator = GetXmlAttribute(attrs, "Creator");
    if (!creator.empty()) {
        info.liveVersion = Utf8ToWide(creator);
        return;
    }
    const std::string major = GetXmlAttribute(attrs, "MajorVersion");
    const std::string minor = GetXmlAttribute(attrs, "MinorVersion");
    if (!major.empty()) {
        info.liveVersion = L"Ableton Live " + Utf8ToWide(major) +
                           (minor.empty() ? L"" : (L"." + Utf8ToWide(minor)));
    }
}

void ParseTempoAndScale(std::string_view xml, AlsProjectInfo& info) {
    // Prefer MasterTrack / MainTrack Tempo -> Manual Value.
    const size_t mainTrackPos = [&]() {
        size_t p = xml.find("<MainTrack>");
        if (p == std::string_view::npos) {
            p = xml.find("<MasterTrack>");
        }
        return p;
    }();

    const std::string_view tempoSearchRegion = (mainTrackPos != std::string_view::npos)
        ? xml.substr(mainTrackPos)
        : xml;

    const size_t tempoPos = tempoSearchRegion.find("<Tempo>");
    if (tempoPos != std::string_view::npos) {
        const size_t tempoEnd = tempoSearchRegion.find("</Tempo>", tempoPos);
        if (tempoEnd != std::string_view::npos) {
            const std::string_view block = tempoSearchRegion.substr(tempoPos, tempoEnd - tempoPos);
            const std::string val = ExtractChildValueAttr(block, "Manual");
            if (!val.empty()) {
                info.tempoBpm = std::strtod(val.c_str(), nullptr);
            }
        }
    }

    // Parse first <ScaleInformation> inside the document.
    const size_t scalePos = xml.find("<ScaleInformation>");
    if (scalePos != std::string_view::npos) {
        const size_t scaleEnd = xml.find("</ScaleInformation>", scalePos);
        if (scaleEnd != std::string_view::npos) {
            const std::string_view block = xml.substr(scalePos, scaleEnd - scalePos);
            const std::string rootStr = ExtractChildValueAttr(block, "RootNote");
            if (!rootStr.empty()) {
                const int rootIdx = std::clamp(std::atoi(rootStr.c_str()), 0, 11);
                info.rootKey = kPitchClassNames[static_cast<size_t>(rootIdx)];
            }
            const std::string scaleName = ExtractChildValueAttr(block, "Name");
            if (!scaleName.empty()) {
                info.scaleName = Utf8ToWide(scaleName);
            }
        }
    }
}

uint32_t CountTagOccurrences(std::string_view xml, std::string_view openTagPrefix) noexcept {
    uint32_t count = 0;
    size_t pos = 0;
    while ((pos = xml.find(openTagPrefix, pos)) != std::string_view::npos) {
        ++count;
        pos += openTagPrefix.size();
    }
    return count;
}

void ParsePlugins(
    std::string_view xml,
    std::string_view openTag,
    std::string_view closeTag,
    std::string_view nameTag,
    std::wstring_view formatLabel,
    std::set<std::pair<std::wstring, std::wstring>>& seen,
    std::vector<AlsPluginEntry>& outPlugins) {
    size_t pos = 0;
    while ((pos = xml.find(openTag, pos)) != std::string_view::npos) {
        const size_t end = xml.find(closeTag, pos);
        if (end == std::string_view::npos) {
            break;
        }
        const std::string_view block = xml.substr(pos, end - pos);
        std::string rawName = ExtractChildValueAttr(block, nameTag);
        if (rawName.empty() && nameTag != "Name") {
            rawName = ExtractChildValueAttr(block, "Name");
        }
        if (!rawName.empty()) {
            std::wstring wName = Utf8ToWide(rawName);
            std::wstring wFmt(formatLabel);
            if (seen.emplace(wFmt, wName).second) {
                outPlugins.push_back(AlsPluginEntry{std::move(wName), std::move(wFmt)});
            }
        }
        pos = end + closeTag.size();
    }
}

void ParseSampleRefs(std::string_view xml, const std::wstring& projectDir, AlsProjectInfo& info) {
    std::set<std::wstring> seenMissing;
    std::set<std::wstring> seenSamplePaths;

    size_t pos = 0;
    while ((pos = xml.find("<SampleRef>", pos)) != std::string_view::npos) {
        const size_t end = xml.find("</SampleRef>", pos);
        if (end == std::string_view::npos) {
            break;
        }
        const std::string_view block = xml.substr(pos, end - pos);
        pos = end + 12;

        const size_t fileRefStart = block.find("<FileRef>");
        const size_t fileRefEnd = (fileRefStart != std::string_view::npos)
            ? block.find("</FileRef>", fileRefStart)
            : std::string_view::npos;
        if (fileRefStart == std::string_view::npos || fileRefEnd == std::string_view::npos) {
            continue;
        }

        const std::string_view fileRef = block.substr(fileRefStart, fileRefEnd - fileRefStart);
        const std::string absRaw = ExtractChildValueAttr(fileRef, "Path");
        const std::string relRaw = ExtractChildValueAttr(fileRef, "RelativePath");

        std::wstring absPath = NormalizeWinSlashes(Utf8ToWide(absRaw));
        std::wstring relPath = NormalizeWinSlashes(Utf8ToWide(relRaw));

        if (absPath.empty() && relPath.empty()) {
            continue;
        }

        std::wstring dedupKey = !absPath.empty() ? absPath : relPath;
        if (!seenSamplePaths.insert(dedupKey).second) {
            continue;
        }

        ++info.totalSampleRefs;

        // Check relative path first (Ableton moves projects cleanly with Samples/Imported/...), then absolute path.
        bool found = false;
        if (!relPath.empty() && !projectDir.empty()) {
            const std::wstring resolved = ResolvePathRelative(projectDir, relPath);
            if (FileExistsNoLock(resolved)) {
                found = true;
            }
        }
        if (!found && !absPath.empty() && FileExistsNoLock(absPath)) {
            found = true;
        }

        if (!found) {
            const std::wstring display = !absPath.empty() ? absPath : relPath;
            if (seenMissing.insert(display).second) {
                info.missingSamples.push_back(display);
            }
        }
    }
}

} // namespace

bool IsAlsExtension(std::wstring_view path) noexcept {
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring_view::npos) {
        return false;
    }
    std::wstring ext;
    ext.reserve(path.size() - dot);
    for (wchar_t ch : path.substr(dot)) {
        ext.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    return ext == L".als";
}

AlsLoadResult LoadAlsProjectNoLock(
    std::wstring_view path,
    const std::atomic<bool>* cancelFlag,
    uint64_t maxDecompressedBytes) {
    AlsLoadResult result;
    if (path.empty()) {
        result.errorMessage = L"Empty .als path.";
        return result;
    }

    std::wstring pathStr(path);

    // Read entire file with full sharing flags and close handle immediately.
    std::vector<std::byte> rawBytes;
    {
        UniqueHandle handle(::CreateFileW(
            pathStr.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_SEQUENTIAL_SCAN,
            nullptr));
        if (!handle) {
            result.errorMessage = L"Failed to open .als project file.";
            return result;
        }

        LARGE_INTEGER sz{};
        if (!::GetFileSizeEx(handle.Get(), &sz) || sz.QuadPart <= 0) {
            result.errorMessage = L".als file is empty.";
            return result;
        }

        rawBytes.resize(static_cast<size_t>(sz.QuadPart));
        uint64_t totalRead = 0;
        const auto totalBytes = static_cast<uint64_t>(sz.QuadPart);
        while (totalRead < totalBytes) {
            if (IsCancelled(cancelFlag)) {
                result.cancelled = true;
                return result;
            }
            const DWORD chunk = static_cast<DWORD>(std::min<uint64_t>(1024ULL * 1024ULL, totalBytes - totalRead));
            DWORD got = 0;
            if (!::ReadFile(handle.Get(), rawBytes.data() + totalRead, chunk, &got, nullptr) || got == 0) {
                break;
            }
            totalRead += got;
        }
        rawBytes.resize(static_cast<size_t>(totalRead));
    }

    std::string xml;
    if (!InflateGzip(rawBytes, xml, maxDecompressedBytes, cancelFlag, result.errorMessage)) {
        if (IsCancelled(cancelFlag)) {
            result.cancelled = true;
        }
        return result;
    }

    auto info = std::make_shared<AlsProjectInfo>();
    info->filePath = pathStr;
    info->fileName = ExtractFileName(pathStr);

    ParseLiveVersion(xml, *info);
    ParseTempoAndScale(xml, *info);

    info->midiTrackCount = CountTagOccurrences(xml, "<MidiTrack ");
    info->audioTrackCount = CountTagOccurrences(xml, "<AudioTrack ");
    info->groupTrackCount = CountTagOccurrences(xml, "<GroupTrack ");
    info->returnTrackCount = CountTagOccurrences(xml, "<ReturnTrack ");

    std::set<std::pair<std::wstring, std::wstring>> seenPlugins;
    ParsePlugins(xml, "<Vst3PluginInfo ", "</Vst3PluginInfo>", "Name", L"VST3", seenPlugins, info->plugins);
    ParsePlugins(xml, "<Vst3PluginInfo>", "</Vst3PluginInfo>", "Name", L"VST3", seenPlugins, info->plugins);
    ParsePlugins(xml, "<VstPluginInfo ", "</VstPluginInfo>", "PlugName", L"VST2", seenPlugins, info->plugins);
    ParsePlugins(xml, "<VstPluginInfo>", "</VstPluginInfo>", "PlugName", L"VST2", seenPlugins, info->plugins);
    ParsePlugins(xml, "<AuPluginInfo ", "</AuPluginInfo>", "Name", L"AU", seenPlugins, info->plugins);
    ParsePlugins(xml, "<AuPluginInfo>", "</AuPluginInfo>", "Name", L"AU", seenPlugins, info->plugins);

    std::sort(info->plugins.begin(), info->plugins.end(), [](const AlsPluginEntry& a, const AlsPluginEntry& b) {
        if (a.name != b.name) {
            return a.name < b.name;
        }
        return a.format < b.format;
    });

    ParseSampleRefs(xml, GetParentDir(pathStr), *info);

    result.info = std::move(info);
    return result;
}

std::wstring FormatAlsSummaryLine(const AlsProjectInfo& info) {
    const std::wstring ver = info.liveVersion.empty() ? L"Ableton Set" : info.liveVersion;
    const std::wstring bpm = (info.tempoBpm > 0.0) ? std::format(L"{:.1f} BPM", info.tempoBpm) : L"? BPM";
    std::wstring key = info.rootKey;
    if (!key.empty() && !info.scaleName.empty()) {
        key += L" " + info.scaleName;
    }
    const uint32_t tracks = info.midiTrackCount + info.audioTrackCount + info.groupTrackCount;

    if (!key.empty()) {
        return std::format(
            L"{} | {} | {} | {} tracks | {} plugins | {} missing",
            ver, bpm, key, tracks, info.plugins.size(), info.missingSamples.size());
    }
    return std::format(
        L"{} | {} | {} tracks | {} plugins | {} missing",
        ver, bpm, tracks, info.plugins.size(), info.missingSamples.size());
}

} // namespace ableton_core
