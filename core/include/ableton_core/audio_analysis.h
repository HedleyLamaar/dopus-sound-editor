#pragma once

#include "ableton_core/audio_buffer.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace ableton_core {

struct AudioAnalysisMetrics {
    std::wstring filePath;
    uint64_t mtimeTicks = 0; // FILETIME ticks (100ns)
    uint64_t sizeBytes = 0;

    double bpm = 0.0;
    std::wstring musicalKey;  // e.g. L"Am", L"C", L"F#m"
    std::wstring camelotKey;  // e.g. L"8A", L"8B", L"11A"
    double integratedLufs = -70.0;
    double peakDbfs = -144.0;
    uint32_t sampleRate = 0;
    uint32_t bitDepth = 0;    // 0 for lossy MP3/VBR
    uint32_t channels = 0;
    double durationSeconds = 0.0;
    bool hasAsdSidecar = false;
};

// Returns true if `<filePath>.asd` exists on disk next to the audio file.
[[nodiscard]] bool HasAsdSidecar(std::wstring_view audioPath) noexcept;

// Queries OS file mtime (100ns FILETIME ticks) and size in bytes without locking.
[[nodiscard]] bool QueryFileFingerprint(
    std::wstring_view filePath,
    uint64_t& outMtimeTicks,
    uint64_t& outSizeBytes) noexcept;

// Computes EBU R128 / ITU-R BS.1770-4 integrated LUFS, peak dBFS, tempo BPM,
// and musical key (standard + Camelot) from an in-memory AudioBuffer.
[[nodiscard]] AudioAnalysisMetrics AnalyzeAudioBuffer(
    const AudioBuffer& buf,
    uint32_t bitDepthHint = 0);

// Lock-free helper: reads file into memory, determines native bit depth, runs AnalyzeAudioBuffer.
[[nodiscard]] bool AnalyzeAudioFileNoLock(
    std::wstring_view filePath,
    AudioAnalysisMetrics& outMetrics,
    std::wstring& outError);

} // namespace ableton_core
