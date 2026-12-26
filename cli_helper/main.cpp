#include "ableton_core/als_parser.h"
#include "ableton_core/audio_analysis.h"
#include "ableton_core/audio_buffer.h"
#include "ableton_core/audio_metadata.h"
#include "ableton_core/cache_db.h"
#include "ableton_core/silence_slicer.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <format>
#include <string>
#include <string_view>
#include <vector>

namespace {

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

std::string JsonEscape(std::wstring_view w) {
    const std::string utf8 = WideToUtf8(w);
    std::string out;
    out.reserve(utf8.size() + 2);
    out.push_back('"');
    for (unsigned char c : utf8) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    out += std::format("\\u{:04x}", static_cast<unsigned int>(c));
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
    return out;
}

std::wstring ExtractFileName(std::wstring_view path) {
    const size_t slash = path.find_last_of(L"\\/");
    return (slash == std::wstring_view::npos) ? std::wstring(path) : std::wstring(path.substr(slash + 1));
}

std::string FormatAudioMetricsJson(const ableton_core::AudioAnalysisMetrics& m, bool cached) {
    return std::format(
        "{{\"kind\":\"audio\",\"name\":{},\"path\":{},\"cached\":{},\"bpm\":{:.1f},"
        "\"key\":{},\"camelot\":{},\"lufs\":{:.1f},\"peak_dbfs\":{:.1f},"
        "\"sample_rate\":{},\"bit_depth\":{},\"channels\":{},\"duration\":{:.3f},\"asd\":{}}}",
        JsonEscape(ExtractFileName(m.filePath)),
        JsonEscape(m.filePath),
        cached ? "true" : "false",
        m.bpm,
        JsonEscape(m.musicalKey),
        JsonEscape(m.camelotKey),
        m.integratedLufs,
        m.peakDbfs,
        m.sampleRate,
        m.bitDepth,
        m.channels,
        m.durationSeconds,
        m.hasAsdSidecar ? "true" : "false");
}

std::string FormatAlsCachedJson(const ableton_core::CachedAlsRow& r) {
    return std::format(
        "{{\"kind\":\"als\",\"name\":{},\"path\":{},\"cached\":true,\"live_version\":{},"
        "\"bpm\":{:.1f},\"key\":{},\"tracks\":{},\"plugins\":{},\"missing_samples\":{},\"summary\":{}}}",
        JsonEscape(ExtractFileName(r.filePath)),
        JsonEscape(r.filePath),
        JsonEscape(r.liveVersion),
        r.bpm,
        JsonEscape(r.keySummary),
        r.trackCount,
        r.pluginCount,
        r.missingSampleCount,
        JsonEscape(r.summaryText));
}

ableton_core::CachedAlsRow AlsInfoToCachedRow(
    const ableton_core::AlsProjectInfo& info,
    uint64_t mtimeTicks,
    uint64_t sizeBytes) {
    ableton_core::CachedAlsRow r;
    r.filePath = info.filePath;
    r.mtimeTicks = mtimeTicks;
    r.sizeBytes = sizeBytes;
    r.liveVersion = info.liveVersion;
    r.bpm = info.tempoBpm;
    r.keySummary = info.rootKey;
    if (!r.keySummary.empty() && !info.scaleName.empty()) {
        r.keySummary += L" " + info.scaleName;
    }
    r.trackCount = info.midiTrackCount + info.audioTrackCount + info.groupTrackCount;
    r.pluginCount = static_cast<uint32_t>(info.plugins.size());
    r.missingSampleCount = static_cast<uint32_t>(info.missingSamples.size());
    r.summaryText = ableton_core::FormatAlsSummaryLine(info);
    return r;
}

struct DirEntry {
    std::wstring fullPath;
    uint64_t mtimeTicks = 0;
    uint64_t sizeBytes = 0;
    bool isAudio = false;
    bool isAls = false;
};

std::vector<DirEntry> EnumerateSupportedFiles(std::wstring_view dirPath) {
    std::vector<DirEntry> out;
    std::wstring clean(dirPath);
    while (!clean.empty() && (clean.back() == L'\\' || clean.back() == L'/')) {
        clean.pop_back();
    }
    if (clean.empty()) {
        return out;
    }

    const std::wstring pattern = clean + L"\\*";
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = ::FindFirstFileW(pattern.c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) {
        return out;
    }

    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            continue;
        }
        const std::wstring name = fd.cFileName;
        const bool isAudio = ableton_core::IsSupportedAudioExtension(name);
        const bool isAls = !isAudio && ableton_core::IsAlsExtension(name);
        if (!isAudio && !isAls) {
            continue;
        }

        ULARGE_INTEGER mt{};
        mt.LowPart = fd.ftLastWriteTime.dwLowDateTime;
        mt.HighPart = fd.ftLastWriteTime.dwHighDateTime;
        ULARGE_INTEGER sz{};
        sz.LowPart = fd.nFileSizeLow;
        sz.HighPart = fd.nFileSizeHigh;

        out.push_back(DirEntry{
            clean + L"\\" + name,
            mt.QuadPart,
            sz.QuadPart,
            isAudio,
            isAls
        });
    } while (::FindNextFileW(hFind, &fd));

    ::FindClose(hFind);
    return out;
}

void PrintUtf8Line(const std::string& json) {
    std::fwrite(json.data(), 1, json.size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

int CmdQueryDir(std::wstring_view dirPath) {
    ableton_core::MetadataCacheDb db;
    db.Open();

    const auto entries = EnumerateSupportedFiles(dirPath);
    uint32_t cacheMisses = 0;

    std::string out = "{\"items\":[";
    bool first = true;
    for (const auto& e : entries) {
        if (e.isAudio) {
            const auto cached = db.LookupAudio(e.fullPath, e.mtimeTicks, e.sizeBytes);
            if (cached) {
                if (!first) out.push_back(',');
                first = false;
                out += FormatAudioMetricsJson(*cached, true);
            } else {
                ++cacheMisses;
                if (!first) out.push_back(',');
                first = false;
                out += std::format(
                    "{{\"kind\":\"audio\",\"name\":{},\"path\":{},\"cached\":false,\"asd\":{}}}",
                    JsonEscape(ExtractFileName(e.fullPath)),
                    JsonEscape(e.fullPath),
                    ableton_core::HasAsdSidecar(e.fullPath) ? "true" : "false");
            }
        } else if (e.isAls) {
            const auto cached = db.LookupAls(e.fullPath, e.mtimeTicks, e.sizeBytes);
            if (cached) {
                if (!first) out.push_back(',');
                first = false;
                out += FormatAlsCachedJson(*cached);
            } else {
                ++cacheMisses;
                if (!first) out.push_back(',');
                first = false;
                out += std::format(
                    "{{\"kind\":\"als\",\"name\":{},\"path\":{},\"cached\":false}}",
                    JsonEscape(ExtractFileName(e.fullPath)),
                    JsonEscape(e.fullPath));
            }
        }
    }
    out += std::format("],\"cache_misses\":{}}}", cacheMisses);
    PrintUtf8Line(out);
    return 0;
}

int CmdAnalyzeDir(std::wstring_view dirPath, bool writeTags) {
    ableton_core::MetadataCacheDb db;
    if (!db.Open()) {
        PrintUtf8Line("{\"ok\":false,\"error\":\"Failed to open SQLite cache database.\"}");
        return 1;
    }

    const auto entries = EnumerateSupportedFiles(dirPath);
    uint32_t analyzed = 0;
    uint32_t skipped = 0;
    uint32_t failed = 0;
    uint32_t tagged = 0;

    for (const auto& e : entries) {
        if (e.isAudio) {
            auto existing = db.LookupAudio(e.fullPath, e.mtimeTicks, e.sizeBytes);
            if (existing) {
                if (writeTags) {
                    const ableton_core::BpmKeyMetadata tags{existing->bpm, existing->musicalKey, existing->camelotKey};
                    const auto wRes = ableton_core::WriteBpmKeyMetadataNoLock(e.fullPath, tags);
                    if (wRes.status == ableton_core::MetadataWriteStatus::Written) {
                        uint64_t newMt = 0, newSz = 0;
                        if (ableton_core::QueryFileFingerprint(e.fullPath, newMt, newSz)) {
                            existing->mtimeTicks = newMt;
                            existing->sizeBytes = newSz;
                            db.UpsertAudio(*existing);
                        }
                        ++tagged;
                    }
                }
                ++skipped;
                continue;
            }
            ableton_core::AudioAnalysisMetrics metrics;
            std::wstring err;
            if (ableton_core::AnalyzeAudioFileNoLock(e.fullPath, metrics, err)) {
                if (writeTags) {
                    const ableton_core::BpmKeyMetadata tags{metrics.bpm, metrics.musicalKey, metrics.camelotKey};
                    const auto wRes = ableton_core::WriteBpmKeyMetadataNoLock(e.fullPath, tags);
                    if (wRes.status == ableton_core::MetadataWriteStatus::Written) {
                        uint64_t newMt = 0, newSz = 0;
                        if (ableton_core::QueryFileFingerprint(e.fullPath, newMt, newSz)) {
                            metrics.mtimeTicks = newMt;
                            metrics.sizeBytes = newSz;
                        }
                        ++tagged;
                    }
                }
                db.UpsertAudio(metrics);
                ++analyzed;
            } else {
                ++failed;
            }
        } else if (e.isAls) {
            if (db.LookupAls(e.fullPath, e.mtimeTicks, e.sizeBytes)) {
                ++skipped;
                continue;
            }
            const auto alsRes = ableton_core::LoadAlsProjectNoLock(e.fullPath);
            if (alsRes.Ok()) {
                db.UpsertAls(AlsInfoToCachedRow(*alsRes.info, e.mtimeTicks, e.sizeBytes));
                ++analyzed;
            } else {
                ++failed;
            }
        }
    }

    PrintUtf8Line(std::format(
        "{{\"ok\":true,\"analyzed\":{},\"skipped\":{},\"failed\":{},\"tagged\":{}}}",
        analyzed, skipped, failed, tagged));
    return 0;
}

int CmdAnalyzeFile(std::wstring_view filePath, bool writeTags) {
    ableton_core::MetadataCacheDb db;
    db.Open();

    ableton_core::AudioAnalysisMetrics metrics;
    std::wstring err;
    if (!ableton_core::AnalyzeAudioFileNoLock(filePath, metrics, err)) {
        PrintUtf8Line(std::format("{{\"ok\":false,\"error\":{}}}", JsonEscape(err)));
        return 1;
    }

    bool tagWritten = false;
    if (writeTags) {
        const ableton_core::BpmKeyMetadata tags{metrics.bpm, metrics.musicalKey, metrics.camelotKey};
        const auto wRes = ableton_core::WriteBpmKeyMetadataNoLock(filePath, tags);
        if (wRes.status == ableton_core::MetadataWriteStatus::Written) {
            uint64_t newMt = 0, newSz = 0;
            if (ableton_core::QueryFileFingerprint(filePath, newMt, newSz)) {
                metrics.mtimeTicks = newMt;
                metrics.sizeBytes = newSz;
            }
            tagWritten = true;
        }
    }

    db.UpsertAudio(metrics);
    PrintUtf8Line(FormatAudioMetricsJson(metrics, tagWritten));
    return 0;
}

int CmdInspectAls(std::wstring_view filePath) {
    const auto res = ableton_core::LoadAlsProjectNoLock(filePath);
    if (!res.Ok()) {
        PrintUtf8Line(std::format("{{\"ok\":false,\"error\":{}}}", JsonEscape(res.errorMessage)));
        return 1;
    }

    const auto& info = *res.info;
    uint64_t mtime = 0, size = 0;
    if (ableton_core::QueryFileFingerprint(filePath, mtime, size)) {
        ableton_core::MetadataCacheDb db;
        if (db.Open()) {
            db.UpsertAls(AlsInfoToCachedRow(info, mtime, size));
        }
    }

    std::string out = std::format(
        "{{\"ok\":true,\"path\":{},\"live_version\":{},\"bpm\":{:.2f},"
        "\"root_key\":{},\"scale\":{},\"midi_tracks\":{},\"audio_tracks\":{},"
        "\"group_tracks\":{},\"return_tracks\":{},\"total_samples\":{},\"plugins\":[",
        JsonEscape(info.filePath),
        JsonEscape(info.liveVersion),
        info.tempoBpm,
        JsonEscape(info.rootKey),
        JsonEscape(info.scaleName),
        info.midiTrackCount,
        info.audioTrackCount,
        info.groupTrackCount,
        info.returnTrackCount,
        info.totalSampleRefs);

    for (size_t i = 0; i < info.plugins.size(); ++i) {
        if (i > 0) out.push_back(',');
        out += std::format(
            "{{\"name\":{},\"format\":{}}}",
            JsonEscape(info.plugins[i].name),
            JsonEscape(info.plugins[i].format));
    }
    out += "],\"missing_samples\":[";
    for (size_t i = 0; i < info.missingSamples.size(); ++i) {
        if (i > 0) out.push_back(',');
        out += JsonEscape(info.missingSamples[i]);
    }
    out += "]}";
    PrintUtf8Line(out);
    return 0;
}

int CmdSlice(int argc, wchar_t* argv[]) {
    if (argc < 3) {
        PrintUtf8Line("{\"ok\":false,\"error\":\"Usage: ableton_cli slice <file> [--out <dir>] [--threshold -48] [--min-silence 150] [--min-slice 80] [--pad 5]\"}");
        return 1;
    }

    const std::wstring inputFile = argv[2];
    ableton_core::SliceOptions opts;

    for (int i = 3; i < argc; ++i) {
        const std::wstring_view arg = argv[i];
        if (arg == L"--out" && i + 1 < argc) {
            opts.outputDir = argv[++i];
        } else if (arg == L"--threshold" && i + 1 < argc) {
            opts.thresholdDbfs = static_cast<float>(std::wcstod(argv[++i], nullptr));
        } else if (arg == L"--min-silence" && i + 1 < argc) {
            opts.minSilenceMs = static_cast<float>(std::wcstod(argv[++i], nullptr));
        } else if (arg == L"--min-slice" && i + 1 < argc) {
            opts.minSliceMs = static_cast<float>(std::wcstod(argv[++i], nullptr));
        } else if (arg == L"--pad" && i + 1 < argc) {
            opts.padMs = static_cast<float>(std::wcstod(argv[++i], nullptr));
        } else if (arg == L"--no-fades") {
            opts.applyMicroFades = false;
        } else if (arg == L"--no-snap") {
            opts.snapZeroCrossings = false;
        }
    }

    const auto res = ableton_core::BatchSliceFileBySilence(inputFile, opts);
    if (!res.ok) {
        PrintUtf8Line(std::format("{{\"ok\":false,\"error\":{}}}", JsonEscape(res.errorMessage)));
        return 1;
    }

    std::string out = std::format("{{\"ok\":true,\"count\":{},\"files\":[", res.exportedPaths.size());
    for (size_t i = 0; i < res.exportedPaths.size(); ++i) {
        if (i > 0) out.push_back(',');
        out += JsonEscape(res.exportedPaths[i]);
    }
    out += "]}";
    PrintUtf8Line(out);
    return 0;
}

int CmdWriteTags(std::wstring_view filePath) {
    ableton_core::MetadataCacheDb db;
    db.Open();

    uint64_t mtime = 0, size = 0;
    ableton_core::AudioAnalysisMetrics metrics;
    bool haveMetrics = false;
    if (ableton_core::QueryFileFingerprint(filePath, mtime, size)) {
        if (auto cached = db.LookupAudio(filePath, mtime, size)) {
            metrics = *cached;
            haveMetrics = true;
        }
    }

    if (!haveMetrics) {
        std::wstring err;
        if (!ableton_core::AnalyzeAudioFileNoLock(filePath, metrics, err)) {
            PrintUtf8Line(std::format("{{\"ok\":false,\"error\":{}}}", JsonEscape(err)));
            return 1;
        }
    }

    const ableton_core::BpmKeyMetadata tags{metrics.bpm, metrics.musicalKey, metrics.camelotKey};
    const auto wRes = ableton_core::WriteBpmKeyMetadataNoLock(filePath, tags);
    if (!wRes.Ok()) {
        PrintUtf8Line(std::format("{{\"ok\":false,\"error\":{}}}", JsonEscape(wRes.message)));
        return 1;
    }

    if (wRes.status == ableton_core::MetadataWriteStatus::Written) {
        uint64_t newMt = 0, newSz = 0;
        if (ableton_core::QueryFileFingerprint(filePath, newMt, newSz)) {
            metrics.mtimeTicks = newMt;
            metrics.sizeBytes = newSz;
        }
    }
    db.UpsertAudio(metrics);

    const char* statusStr = (wRes.status == ableton_core::MetadataWriteStatus::Written)
        ? "written"
        : (wRes.status == ableton_core::MetadataWriteStatus::AlreadyUpToDate ? "up_to_date" : "skipped");
    PrintUtf8Line(std::format(
        "{{\"ok\":true,\"status\":\"{}\",\"bpm\":{:.1f},\"key\":{},\"message\":{}}}",
        statusStr, metrics.bpm, JsonEscape(metrics.musicalKey), JsonEscape(wRes.message)));
    return 0;
}

} // namespace

int wmain(int argc, wchar_t* argv[]) {
    if (argc < 2) {
        PrintUtf8Line("{\"ok\":false,\"error\":\"Commands: query-dir, analyze-dir, analyze-file, write-tags, inspect-als, slice\"}");
        return 1;
    }

    bool writeTags = false;
    for (int i = 3; i < argc; ++i) {
        if (std::wstring_view(argv[i]) == L"--write-tags") {
            writeTags = true;
        }
    }

    const std::wstring_view cmd = argv[1];
    if (cmd == L"query-dir" && argc >= 3) {
        return CmdQueryDir(argv[2]);
    }
    if (cmd == L"analyze-dir" && argc >= 3) {
        return CmdAnalyzeDir(argv[2], writeTags);
    }
    if (cmd == L"analyze-file" && argc >= 3) {
        return CmdAnalyzeFile(argv[2], writeTags);
    }
    if (cmd == L"write-tags" && argc >= 3) {
        return CmdWriteTags(argv[2]);
    }
    if (cmd == L"inspect-als" && argc >= 3) {
        return CmdInspectAls(argv[2]);
    }
    if (cmd == L"slice") {
        return CmdSlice(argc, argv);
    }

    PrintUtf8Line("{\"ok\":false,\"error\":\"Unknown command or missing argument.\"}");
    return 1;
}
