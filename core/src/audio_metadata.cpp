#include "ableton_core/audio_metadata.h"
#include "ableton_core/win32_raii.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <cwctype>
#include <format>
#include <limits>
#include <string>
#include <vector>

namespace ableton_core {

namespace {

std::wstring FormatWin32Error(DWORD errCode) {
    LPWSTR buffer = nullptr;
    const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    const DWORD length = ::FormatMessageW(
        flags, nullptr, errCode, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&buffer), 0, nullptr);
    std::wstring msg;
    if (length > 0 && buffer != nullptr) {
        msg.assign(buffer, length);
        while (!msg.empty() && (msg.back() == L'\r' || msg.back() == L'\n' || msg.back() == L' ')) {
            msg.pop_back();
        }
        ::LocalFree(buffer);
    } else {
        msg = L"Win32 error " + std::to_wstring(errCode);
    }
    return msg;
}

std::string WideToUtf8(std::wstring_view w) {
    if (w.empty()) {
        return {};
    }
    const int needed = ::WideCharToMultiByte(
        CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    ::WideCharToMultiByte(
        CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::string FormatBpmString(double bpm) {
    if (bpm <= 0.0 || !std::isfinite(bpm)) {
        return {};
    }
    const double rounded = std::round(bpm);
    if (std::fabs(bpm - rounded) < 0.05) {
        return std::format("{}", static_cast<int>(rounded));
    }
    return std::format("{:.1f}", bpm);
}

std::string TrimNullAndSpace(const std::string& s) {
    size_t start = 0;
    size_t end = s.size();
    while (start < end && (s[start] == ' ' || s[start] == '\t' || s[start] == '\0')) {
        ++start;
    }
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\0')) {
        --end;
    }
    return s.substr(start, end - start);
}

std::string ToLowerAscii(std::string_view s) {
    std::string out(s);
    for (char& ch : out) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return out;
}

std::wstring GetExtLower(std::wstring_view path) {
    const size_t dot = path.find_last_of(L'.');
    const size_t slash = path.find_last_of(L"\\/");
    if (dot == std::wstring_view::npos || (slash != std::wstring_view::npos && dot < slash)) {
        return {};
    }
    std::wstring ext(path.substr(dot));
    for (wchar_t& ch : ext) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return ext;
}

uint32_t ReadBe32(const std::byte* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

uint32_t ReadLe32(const std::byte* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

void WriteBe32(std::byte* p, uint32_t v) noexcept {
    p[0] = static_cast<std::byte>((v >> 24) & 0xFFu);
    p[1] = static_cast<std::byte>((v >> 16) & 0xFFu);
    p[2] = static_cast<std::byte>((v >> 8) & 0xFFu);
    p[3] = static_cast<std::byte>(v & 0xFFu);
}

void WriteLe32(std::byte* p, uint32_t v) noexcept {
    p[0] = static_cast<std::byte>(v & 0xFFu);
    p[1] = static_cast<std::byte>((v >> 8) & 0xFFu);
    p[2] = static_cast<std::byte>((v >> 16) & 0xFFu);
    p[3] = static_cast<std::byte>((v >> 24) & 0xFFu);
}

void AppendLe32(std::vector<std::byte>& out, uint32_t v) {
    const size_t pos = out.size();
    out.resize(pos + 4);
    WriteLe32(out.data() + pos, v);
}

void AppendBe32(std::vector<std::byte>& out, uint32_t v) {
    const size_t pos = out.size();
    out.resize(pos + 4);
    WriteBe32(out.data() + pos, v);
}

uint32_t ReadSynchsafe(const std::byte* p) noexcept {
    return ((static_cast<uint32_t>(p[0]) & 0x7Fu) << 21) |
           ((static_cast<uint32_t>(p[1]) & 0x7Fu) << 14) |
           ((static_cast<uint32_t>(p[2]) & 0x7Fu) << 7) |
           (static_cast<uint32_t>(p[3]) & 0x7Fu);
}

void WriteSynchsafe(std::byte* p, uint32_t v) noexcept {
    p[0] = static_cast<std::byte>((v >> 21) & 0x7Fu);
    p[1] = static_cast<std::byte>((v >> 14) & 0x7Fu);
    p[2] = static_cast<std::byte>((v >> 7) & 0x7Fu);
    p[3] = static_cast<std::byte>(v & 0x7Fu);
}

bool BytesEqualTag(const std::byte* p, const char tag[4]) noexcept {
    return std::memcmp(p, tag, 4) == 0;
}

bool ReadFileIntoMemoryNoLock(
    const std::wstring& path,
    std::vector<std::byte>& outBytes,
    uint64_t maxFileBytes,
    std::wstring& outError) {
    const DWORD attrs = ::GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        outError = L"File not found: " + FormatWin32Error(::GetLastError());
        return false;
    }
    if ((attrs & FILE_ATTRIBUTE_READONLY) != 0) {
        outError = L"File is read-only.";
        return false;
    }

    UniqueHandle fileHandle(::CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr));
    if (!fileHandle) {
        outError = L"Failed to open file: " + FormatWin32Error(::GetLastError());
        return false;
    }

    LARGE_INTEGER sizeLi{};
    if (!::GetFileSizeEx(fileHandle.Get(), &sizeLi) || sizeLi.QuadPart <= 0) {
        outError = L"File is empty or unreadable.";
        return false;
    }
    const auto totalBytes = static_cast<uint64_t>(sizeLi.QuadPart);
    if (totalBytes > maxFileBytes) {
        outError = L"File exceeds metadata update size limit.";
        return false;
    }

    outBytes.resize(static_cast<size_t>(totalBytes));
    uint64_t totalRead = 0;
    constexpr DWORD kChunk = 1024 * 1024;
    while (totalRead < totalBytes) {
        const DWORD toRead = static_cast<DWORD>(std::min<uint64_t>(kChunk, totalBytes - totalRead));
        DWORD readNow = 0;
        if (!::ReadFile(fileHandle.Get(), outBytes.data() + totalRead, toRead, &readNow, nullptr)) {
            outError = L"Failed reading file: " + FormatWin32Error(::GetLastError());
            return false;
        }
        if (readNow == 0) {
            break;
        }
        totalRead += readNow;
    }
    outBytes.resize(static_cast<size_t>(totalRead));
    return true;
}

bool WriteBytesAtomic(
    const std::wstring& targetPath,
    const std::vector<std::byte>& bytes,
    std::wstring& outError) {
    const std::wstring tempPath = std::format(L"{}.dopus_meta_{}", targetPath, ::GetTickCount64());
    {
        UniqueHandle outFile(::CreateFileW(
            tempPath.c_str(),
            GENERIC_WRITE,
            0,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr));
        if (!outFile) {
            outError = L"Failed to create temp file: " + FormatWin32Error(::GetLastError());
            return false;
        }

        size_t offset = 0;
        constexpr DWORD kChunk = 1024 * 1024;
        while (offset < bytes.size()) {
            const DWORD toWrite = static_cast<DWORD>(std::min<size_t>(kChunk, bytes.size() - offset));
            DWORD written = 0;
            if (!::WriteFile(outFile.Get(), bytes.data() + offset, toWrite, &written, nullptr) || written != toWrite) {
                outError = L"Failed writing temp file: " + FormatWin32Error(::GetLastError());
                outFile.Reset();
                ::DeleteFileW(tempPath.c_str());
                return false;
            }
            offset += written;
        }
        ::FlushFileBuffers(outFile.Get());
    }

    if (!::MoveFileExW(tempPath.c_str(), targetPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        outError = L"Failed replacing file: " + FormatWin32Error(::GetLastError());
        ::DeleteFileW(tempPath.c_str());
        return false;
    }
    return true;
}

std::string DecodeId3TextPayload(const std::byte* payload, uint32_t size) {
    if (size <= 1) {
        return {};
    }
    const uint8_t enc = static_cast<uint8_t>(payload[0]);
    const char* raw = reinterpret_cast<const char*>(payload + 1);
    const size_t len = size - 1;
    if (enc == 0 || enc == 3) { // ISO-8859-1 or UTF-8
        return TrimNullAndSpace(std::string(raw, len));
    }
    // Simple UTF-16LE/BE ASCII extraction for comparison
    if ((enc == 1 || enc == 2) && len >= 2) {
        size_t start = 0;
        bool bigEndian = (enc == 2);
        if (enc == 1) {
            if (static_cast<uint8_t>(raw[0]) == 0xFE && static_cast<uint8_t>(raw[1]) == 0xFF) {
                bigEndian = true;
                start = 2;
            } else if (static_cast<uint8_t>(raw[0]) == 0xFF && static_cast<uint8_t>(raw[1]) == 0xFE) {
                bigEndian = false;
                start = 2;
            }
        }
        std::string ascii;
        for (size_t i = start; i + 1 < len; i += 2) {
            const uint8_t lo = static_cast<uint8_t>(raw[bigEndian ? i + 1 : i]);
            const uint8_t hi = static_cast<uint8_t>(raw[bigEndian ? i : i + 1]);
            if (hi == 0 && lo == 0) break;
            if (hi == 0 && lo < 0x80) ascii.push_back(static_cast<char>(lo));
        }
        return TrimNullAndSpace(ascii);
    }
    return {};
}

void AppendId3TextFrame(
    std::vector<std::byte>& framesOut,
    const char id[4],
    const std::string& value,
    bool isV24) {
    if (value.empty()) {
        return;
    }
    const uint32_t payloadSize = static_cast<uint32_t>(1 + value.size());
    const size_t headerPos = framesOut.size();
    framesOut.resize(headerPos + 10);
    std::memcpy(framesOut.data() + headerPos, id, 4);
    if (isV24) {
        WriteSynchsafe(framesOut.data() + headerPos + 4, payloadSize);
    } else {
        WriteBe32(framesOut.data() + headerPos + 4, payloadSize);
    }
    framesOut[headerPos + 8] = std::byte{0};
    framesOut[headerPos + 9] = std::byte{0};
    // Encoding byte 0x03 = UTF-8 for v2.4, 0x00 = ISO-8859-1 for v2.3 (ASCII BPM/Key works in both)
    framesOut.push_back(static_cast<std::byte>(isV24 ? 0x03 : 0x00));
    for (char ch : value) {
        framesOut.push_back(static_cast<std::byte>(ch));
    }
}

enum class Id3BuildStatus {
    Updated,
    AlreadyUpToDate,
    Unsupported
};

Id3BuildStatus BuildUpdatedId3Tag(
    const std::byte* existingData,
    size_t existingSize,
    const std::string& bpmStr,
    const std::string& keyStr,
    std::vector<std::byte>& outTag,
    std::wstring& outError) {
    bool hasExisting = false;
    bool isV24 = false;
    std::vector<std::byte> keptFrames;
    std::string oldBpm;
    std::string oldKey;

    if (existingData != nullptr && existingSize >= 10 &&
        std::memcmp(existingData, "ID3", 3) == 0) {
        const uint8_t majorVer = static_cast<uint8_t>(existingData[3]);
        const uint8_t flags = static_cast<uint8_t>(existingData[5]);
        if ((majorVer != 3 && majorVer != 4) || (flags & 0x80u) != 0) {
            outError = L"Unsupported ID3v2 version or unsynchronized header.";
            return Id3BuildStatus::Unsupported;
        }
        hasExisting = true;
        isV24 = (majorVer == 4);

        const uint32_t tagBodySize = ReadSynchsafe(existingData + 6);
        const size_t bodyEnd = std::min<size_t>(existingSize, 10 + static_cast<size_t>(tagBodySize));
        size_t pos = 10;

        // Skip optional extended header
        if ((flags & 0x40u) != 0 && pos + 4 <= bodyEnd) {
            const uint32_t extSize = isV24 ? ReadSynchsafe(existingData + pos) : ReadBe32(existingData + pos);
            pos += static_cast<size_t>(extSize) + (isV24 ? 0u : 4u);
        }

        while (pos + 10 <= bodyEnd) {
            if (existingData[pos] == std::byte{0}) {
                break; // Padding reached
            }
            const char* fid = reinterpret_cast<const char*>(existingData + pos);
            const uint32_t frameSize = isV24 ? ReadSynchsafe(existingData + pos + 4) : ReadBe32(existingData + pos + 4);
            if (frameSize == 0 || pos + 10 + static_cast<size_t>(frameSize) > bodyEnd) {
                break;
            }
            if (std::memcmp(fid, "TBPM", 4) == 0) {
                oldBpm = DecodeId3TextPayload(existingData + pos + 10, frameSize);
            } else if (std::memcmp(fid, "TKEY", 4) == 0) {
                oldKey = DecodeId3TextPayload(existingData + pos + 10, frameSize);
            } else {
                keptFrames.insert(
                    keptFrames.end(),
                    existingData + pos,
                    existingData + pos + 10 + static_cast<size_t>(frameSize));
            }
            pos += 10 + static_cast<size_t>(frameSize);
        }
    }

    const std::string targetBpm = bpmStr.empty() ? oldBpm : bpmStr;
    const std::string targetKey = keyStr.empty() ? oldKey : keyStr;

    if (hasExisting && targetBpm == oldBpm && targetKey == oldKey) {
        return Id3BuildStatus::AlreadyUpToDate;
    }

    if (!targetBpm.empty()) {
        AppendId3TextFrame(keptFrames, "TBPM", targetBpm, isV24);
    }
    if (!targetKey.empty()) {
        AppendId3TextFrame(keptFrames, "TKEY", targetKey, isV24);
    }

    outTag.clear();
    outTag.resize(10);
    outTag[0] = std::byte{'I'};
    outTag[1] = std::byte{'D'};
    outTag[2] = std::byte{'3'};
    outTag[3] = static_cast<std::byte>(isV24 ? 4 : 3);
    outTag[4] = std::byte{0};
    outTag[5] = std::byte{0};
    WriteSynchsafe(outTag.data() + 6, static_cast<uint32_t>(keptFrames.size()));
    outTag.insert(outTag.end(), keptFrames.begin(), keptFrames.end());
    return Id3BuildStatus::Updated;
}

MetadataWriteResult WriteMp3Tags(
    const std::wstring& path,
    std::vector<std::byte>& fileBytes,
    const std::string& bpmStr,
    const std::string& keyStr) {
    MetadataWriteResult res;
    size_t audioStart = 0;
    const std::byte* existingPtr = nullptr;
    size_t existingLen = 0;

    if (fileBytes.size() >= 10 && std::memcmp(fileBytes.data(), "ID3", 3) == 0) {
        const uint32_t tagSize = ReadSynchsafe(fileBytes.data() + 6);
        const size_t fullTagSize = 10 + static_cast<size_t>(tagSize);
        if (fullTagSize <= fileBytes.size()) {
            existingPtr = fileBytes.data();
            existingLen = fullTagSize;
            audioStart = fullTagSize;
        }
    }

    std::vector<std::byte> newTag;
    const Id3BuildStatus st = BuildUpdatedId3Tag(existingPtr, existingLen, bpmStr, keyStr, newTag, res.message);
    if (st == Id3BuildStatus::AlreadyUpToDate) {
        res.status = MetadataWriteStatus::AlreadyUpToDate;
        return res;
    }
    if (st != Id3BuildStatus::Updated) {
        res.status = MetadataWriteStatus::Failed;
        return res;
    }

    std::vector<std::byte> out;
    out.reserve(newTag.size() + (fileBytes.size() - audioStart));
    out.insert(out.end(), newTag.begin(), newTag.end());
    out.insert(out.end(), fileBytes.begin() + static_cast<std::ptrdiff_t>(audioStart), fileBytes.end());

    if (!WriteBytesAtomic(path, out, res.message)) {
        res.status = MetadataWriteStatus::Failed;
        return res;
    }
    res.status = MetadataWriteStatus::Written;
    res.message = L"Saved BPM/Key to MP3 ID3v2 tag";
    return res;
}

MetadataWriteResult WriteRiffOrAiffTags(
    const std::wstring& path,
    std::vector<std::byte>& fileBytes,
    const std::string& bpmStr,
    const std::string& keyStr,
    bool isAiff) {
    MetadataWriteResult res;
    if (fileBytes.size() < 12) {
        res.status = MetadataWriteStatus::Failed;
        res.message = L"File too small to contain valid header.";
        return res;
    }

    if (isAiff) {
        if (!BytesEqualTag(fileBytes.data(), "FORM") ||
            (!BytesEqualTag(fileBytes.data() + 8, "AIFF") && !BytesEqualTag(fileBytes.data() + 8, "AIFC"))) {
            res.status = MetadataWriteStatus::UnsupportedFormat;
            res.message = L"Unrecognized AIFF header.";
            return res;
        }
    } else {
        if (!BytesEqualTag(fileBytes.data(), "RIFF") || !BytesEqualTag(fileBytes.data() + 8, "WAVE")) {
            res.status = MetadataWriteStatus::UnsupportedFormat;
            res.message = L"Only standard RIFF WAVE files support auto-tagging.";
            return res;
        }
    }

    std::vector<std::byte> out;
    out.reserve(fileBytes.size() + 256);
    out.insert(out.end(), fileBytes.begin(), fileBytes.begin() + 12);

    std::vector<std::byte> existingId3;
    size_t pos = 12;
    while (pos + 8 <= fileBytes.size()) {
        const std::byte* hdr = fileBytes.data() + pos;
        const uint32_t chunkSize = isAiff ? ReadBe32(hdr + 4) : ReadLe32(hdr + 4);
        const size_t paddedSize = static_cast<size_t>(chunkSize) + (chunkSize & 1u);
        if (pos + 8 + static_cast<size_t>(chunkSize) > fileBytes.size()) {
            // Preserve any trailing bytes verbatim
            out.insert(out.end(), fileBytes.begin() + static_cast<std::ptrdiff_t>(pos), fileBytes.end());
            break;
        }

        const bool isId3Chunk = BytesEqualTag(hdr, "id3 ") || BytesEqualTag(hdr, "ID3 ");
        if (isId3Chunk) {
            existingId3.assign(hdr + 8, hdr + 8 + static_cast<size_t>(chunkSize));
        } else {
            const size_t endCopy = std::min<size_t>(fileBytes.size(), pos + 8 + paddedSize);
            out.insert(out.end(), fileBytes.begin() + static_cast<std::ptrdiff_t>(pos), fileBytes.begin() + static_cast<std::ptrdiff_t>(endCopy));
        }
        pos += 8 + paddedSize;
    }

    std::vector<std::byte> newTag;
    const Id3BuildStatus st = BuildUpdatedId3Tag(
        existingId3.empty() ? nullptr : existingId3.data(),
        existingId3.size(),
        bpmStr,
        keyStr,
        newTag,
        res.message);

    if (st == Id3BuildStatus::AlreadyUpToDate) {
        res.status = MetadataWriteStatus::AlreadyUpToDate;
        return res;
    }
    if (st != Id3BuildStatus::Updated) {
        res.status = MetadataWriteStatus::Failed;
        return res;
    }

    const char* chunkId = isAiff ? "ID3 " : "id3 ";
    const size_t id3HeaderPos = out.size();
    out.resize(id3HeaderPos + 8);
    std::memcpy(out.data() + id3HeaderPos, chunkId, 4);
    if (isAiff) {
        WriteBe32(out.data() + id3HeaderPos + 4, static_cast<uint32_t>(newTag.size()));
    } else {
        WriteLe32(out.data() + id3HeaderPos + 4, static_cast<uint32_t>(newTag.size()));
    }
    out.insert(out.end(), newTag.begin(), newTag.end());
    if ((newTag.size() & 1u) != 0) {
        out.push_back(std::byte{0});
    }

    if (out.size() - 8 > std::numeric_limits<uint32_t>::max()) {
        res.status = MetadataWriteStatus::Failed;
        res.message = L"Resulting file exceeds 4 GB RIFF/IFF limit.";
        return res;
    }
    if (isAiff) {
        WriteBe32(out.data() + 4, static_cast<uint32_t>(out.size() - 8));
    } else {
        WriteLe32(out.data() + 4, static_cast<uint32_t>(out.size() - 8));
    }

    if (!WriteBytesAtomic(path, out, res.message)) {
        res.status = MetadataWriteStatus::Failed;
        return res;
    }
    res.status = MetadataWriteStatus::Written;
    res.message = isAiff ? L"Saved BPM/Key to AIFF ID3 chunk" : L"Saved BPM/Key to WAV ID3 chunk";
    return res;
}

MetadataWriteResult WriteFlacTags(
    const std::wstring& path,
    std::vector<std::byte>& fileBytes,
    const std::string& bpmStr,
    const std::string& keyStr) {
    MetadataWriteResult res;
    if (fileBytes.size() < 4 || !BytesEqualTag(fileBytes.data(), "fLaC")) {
        res.status = MetadataWriteStatus::UnsupportedFormat;
        res.message = L"Unrecognized FLAC header.";
        return res;
    }

    struct RawBlock {
        uint8_t type;
        std::vector<std::byte> data;
    };

    std::vector<RawBlock> blocks;
    std::string vendor = "DOpusAbletonSuite";
    std::vector<std::string> comments;
    std::string oldBpm;
    std::string oldKey;
    bool hadVorbis = false;

    size_t pos = 4;
    while (pos + 4 <= fileBytes.size()) {
        const uint8_t b0 = static_cast<uint8_t>(fileBytes[pos]);
        const bool isLast = (b0 & 0x80u) != 0;
        const uint8_t bType = b0 & 0x7Fu;
        const uint32_t len = (static_cast<uint32_t>(fileBytes[pos + 1]) << 16) |
                             (static_cast<uint32_t>(fileBytes[pos + 2]) << 8) |
                             static_cast<uint32_t>(fileBytes[pos + 3]);
        if (pos + 4 + static_cast<size_t>(len) > fileBytes.size()) {
            res.status = MetadataWriteStatus::Failed;
            res.message = L"Corrupt FLAC metadata block.";
            return res;
        }

        const std::byte* body = fileBytes.data() + pos + 4;
        if (bType == 4) { // VORBIS_COMMENT
            hadVorbis = true;
            if (len >= 8) {
                const uint32_t vendorLen = ReadLe32(body);
                size_t cPos = 4;
                if (cPos + vendorLen + 4 <= len) {
                    vendor.assign(reinterpret_cast<const char*>(body + cPos), vendorLen);
                    cPos += vendorLen;
                    const uint32_t count = ReadLe32(body + cPos);
                    cPos += 4;
                    for (uint32_t i = 0; i < count && cPos + 4 <= len; ++i) {
                        const uint32_t clen = ReadLe32(body + cPos);
                        cPos += 4;
                        if (cPos + clen > len) break;
                        std::string entry(reinterpret_cast<const char*>(body + cPos), clen);
                        cPos += clen;

                        const size_t eq = entry.find('=');
                        if (eq != std::string::npos) {
                            const std::string kLow = ToLowerAscii(entry.substr(0, eq));
                            const std::string val = TrimNullAndSpace(entry.substr(eq + 1));
                            if (kLow == "bpm" || kLow == "tempo") {
                                oldBpm = val;
                                continue;
                            }
                            if (kLow == "initialkey" || kLow == "key") {
                                if (oldKey.empty()) oldKey = val;
                                continue;
                            }
                        }
                        comments.push_back(std::move(entry));
                    }
                }
            }
        } else {
            blocks.push_back(RawBlock{bType, std::vector<std::byte>(body, body + len)});
        }

        pos += 4 + static_cast<size_t>(len);
        if (isLast) {
            break;
        }
    }

    const std::string targetBpm = bpmStr.empty() ? oldBpm : bpmStr;
    const std::string targetKey = keyStr.empty() ? oldKey : keyStr;
    if (hadVorbis && targetBpm == oldBpm && targetKey == oldKey) {
        res.status = MetadataWriteStatus::AlreadyUpToDate;
        return res;
    }

    if (!targetBpm.empty()) {
        comments.push_back("BPM=" + targetBpm);
    }
    if (!targetKey.empty()) {
        comments.push_back("INITIALKEY=" + targetKey);
    }

    std::vector<std::byte> vorbisBody;
    AppendLe32(vorbisBody, static_cast<uint32_t>(vendor.size()));
    for (char ch : vendor) vorbisBody.push_back(static_cast<std::byte>(ch));
    AppendLe32(vorbisBody, static_cast<uint32_t>(comments.size()));
    for (const auto& c : comments) {
        AppendLe32(vorbisBody, static_cast<uint32_t>(c.size()));
        for (char ch : c) vorbisBody.push_back(static_cast<std::byte>(ch));
    }
    blocks.push_back(RawBlock{4u, std::move(vorbisBody)});

    std::vector<std::byte> out;
    out.reserve(fileBytes.size() + 256);
    out.push_back(std::byte{'f'});
    out.push_back(std::byte{'L'});
    out.push_back(std::byte{'a'});
    out.push_back(std::byte{'C'});

    for (size_t i = 0; i < blocks.size(); ++i) {
        const bool isLast = (i + 1 == blocks.size());
        const uint32_t len = static_cast<uint32_t>(blocks[i].data.size());
        out.push_back(static_cast<std::byte>((isLast ? 0x80u : 0x00u) | (blocks[i].type & 0x7Fu)));
        out.push_back(static_cast<std::byte>((len >> 16) & 0xFFu));
        out.push_back(static_cast<std::byte>((len >> 8) & 0xFFu));
        out.push_back(static_cast<std::byte>(len & 0xFFu));
        out.insert(out.end(), blocks[i].data.begin(), blocks[i].data.end());
    }

    // Append untouched FLAC audio frames
    out.insert(out.end(), fileBytes.begin() + static_cast<std::ptrdiff_t>(pos), fileBytes.end());

    if (!WriteBytesAtomic(path, out, res.message)) {
        res.status = MetadataWriteStatus::Failed;
        return res;
    }
    res.status = MetadataWriteStatus::Written;
    res.message = L"Saved BPM/Key to FLAC Vorbis tags";
    return res;
}

} // namespace

MetadataWriteResult WriteBpmKeyMetadataNoLock(
    std::wstring_view filePath,
    const BpmKeyMetadata& tags,
    uint64_t maxFileBytes) {
    MetadataWriteResult res;
    if (filePath.empty()) {
        res.status = MetadataWriteStatus::Failed;
        res.message = L"Empty file path.";
        return res;
    }

    const std::string bpmStr = FormatBpmString(tags.bpm);
    const std::string keyStr = WideToUtf8(tags.musicalKey);
    if (bpmStr.empty() && keyStr.empty()) {
        res.status = MetadataWriteStatus::SkippedEmpty;
        return res;
    }

    const std::wstring ext = GetExtLower(filePath);
    const bool isMp3 = (ext == L".mp3");
    const bool isWav = (ext == L".wav" || ext == L".wave");
    const bool isAiff = (ext == L".aiff" || ext == L".aif" || ext == L".aifc");
    const bool isFlac = (ext == L".flac");

    if (!isMp3 && !isWav && !isAiff && !isFlac) {
        res.status = MetadataWriteStatus::UnsupportedFormat;
        res.message = L"Metadata auto-save supports WAV, AIFF, FLAC, and MP3.";
        return res;
    }

    std::wstring pathStr(filePath);
    std::vector<std::byte> fileBytes;
    if (!ReadFileIntoMemoryNoLock(pathStr, fileBytes, maxFileBytes, res.message)) {
        res.status = MetadataWriteStatus::Failed;
        return res;
    }

    if (isMp3) {
        return WriteMp3Tags(pathStr, fileBytes, bpmStr, keyStr);
    }
    if (isWav) {
        return WriteRiffOrAiffTags(pathStr, fileBytes, bpmStr, keyStr, false);
    }
    if (isAiff) {
        return WriteRiffOrAiffTags(pathStr, fileBytes, bpmStr, keyStr, true);
    }
    return WriteFlacTags(pathStr, fileBytes, bpmStr, keyStr);
}

} // namespace ableton_core
