#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ableton_core {

struct AlsPluginEntry {
    std::wstring name;
    std::wstring format; // L"VST3", L"VST2", L"AU"
};

struct AlsProjectInfo {
    std::wstring filePath;
    std::wstring fileName;
    std::wstring liveVersion;    // e.g. L"Ableton Live 12.1.5"
    double tempoBpm = 0.0;
    std::wstring rootKey;        // e.g. L"C", L"F#"
    std::wstring scaleName;      // e.g. L"Minor", L"Major"

    uint32_t midiTrackCount = 0;
    uint32_t audioTrackCount = 0;
    uint32_t groupTrackCount = 0;
    uint32_t returnTrackCount = 0;

    std::vector<AlsPluginEntry> plugins;
    uint32_t totalSampleRefs = 0;
    std::vector<std::wstring> missingSamples;
};

struct AlsLoadResult {
    std::shared_ptr<const AlsProjectInfo> info;
    std::wstring errorMessage;
    bool cancelled = false;

    [[nodiscard]] bool Ok() const noexcept { return info != nullptr && !cancelled; }
};

[[nodiscard]] bool IsAlsExtension(std::wstring_view path) noexcept;

// Reads an Ableton Live Set (.als) using FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
// closes the handle immediately (zero lock), inflates the gzip stream via zlib, and extracts
// version, tempo, scale, tracks, third-party plugins, and missing sample references.
[[nodiscard]] AlsLoadResult LoadAlsProjectNoLock(
    std::wstring_view path,
    const std::atomic<bool>* cancelFlag = nullptr,
    uint64_t maxDecompressedBytes = 128ULL * 1024ULL * 1024ULL);

// Formats a concise single-line summary suitable for DOpus InfoTips / DVP_GetFileInfoFileW.
[[nodiscard]] std::wstring FormatAlsSummaryLine(const AlsProjectInfo& info);

} // namespace ableton_core
