#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ableton_core {

struct PeakBin {
    float minVal = 0.0f;
    float maxVal = 0.0f;
    float rms = 0.0f;
};

struct WaveformMipLevel {
    uint32_t framesPerBin = 0;
    uint32_t binCount = 0;
    // Flat storage: [channel * binCount + binIndex]
    std::vector<PeakBin> bins;

    [[nodiscard]] const PeakBin& At(uint32_t channel, uint32_t binIndex) const noexcept {
        return bins[static_cast<size_t>(channel) * binCount + binIndex];
    }
};

struct WaveformPyramid {
    uint32_t channels = 0;
    uint64_t totalFrames = 0;
    std::vector<WaveformMipLevel> levels;

    void Build(const std::vector<float>& interleavedSamples, uint32_t numChannels, uint64_t numFrames);

    // Queries min/max/RMS over [startFrame, endFrame) for a single channel.
    // Falls back to raw interleavedSamples when zoomed below the finest mip level.
    [[nodiscard]] PeakBin QueryRange(
        const std::vector<float>& interleavedSamples,
        uint32_t channel,
        uint64_t startFrame,
        uint64_t endFrame) const noexcept;
};

struct AudioMarker {
    uint64_t frame = 0;
    std::wstring label;
};

struct AudioBuffer {
    std::wstring filePath;
    std::wstring fileName;
    std::wstring formatLabel;

    uint32_t sampleRate = 0;
    uint32_t channels = 0;
    uint64_t frameCount = 0;
    uint64_t fileSizeBytes = 0;

    float peakLinear = 0.0f;
    float peakDbfs = -144.0f;
    double durationSeconds = 0.0;

    // Interleaved float32 PCM: frameCount * channels elements.
    std::vector<float> samples;
    WaveformPyramid pyramid;

    // Cue / marker points (loaded from WAV RIFF cue/labl chunks or SQLite cache).
    std::vector<AudioMarker> markers;
    bool markersFromFile = false;
};

struct AudioLoadResult {
    std::shared_ptr<const AudioBuffer> buffer;
    std::wstring errorMessage;
    bool cancelled = false;

    [[nodiscard]] bool Ok() const noexcept { return buffer != nullptr && !cancelled; }
};

// Returns true if path has a supported audio extension (.wav, .flac, .aiff, .aif, .mp3).
[[nodiscard]] bool IsSupportedAudioExtension(std::wstring_view path) noexcept;

// Returns true if path has a WAV extension (.wav or .wave).
[[nodiscard]] bool IsWavExtension(std::wstring_view path) noexcept;

// Reads the entire audio file into memory with FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
// immediately closes the Win32 file handle (zero disk lock), and decodes via libsndfile virtual I/O.
[[nodiscard]] AudioLoadResult LoadAudioFileNoLock(
    std::wstring_view path,
    const std::atomic<bool>* cancelFlag = nullptr,
    uint64_t maxFileBytes = 512ULL * 1024ULL * 1024ULL);

} // namespace ableton_core
