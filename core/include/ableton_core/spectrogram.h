#pragma once

#include "ableton_core/audio_buffer.h"

#include <cstdint>
#include <vector>

namespace ableton_core {

struct BufferLoudnessStats {
    double integratedLufs = -70.0;
    double rmsDbfs = -144.0;
    double truePeakDbtp = -144.0;
    double peakDbfs = -144.0;
    bool clipped = false;
};

struct SpectrogramData {
    uint32_t widthCols = 0;
    uint32_t heightBins = 0;
    // Row-major BGRA pixels (heightBins * widthCols * 4 bytes), top row = highest frequency.
    std::vector<uint8_t> bgraPixels;

    [[nodiscard]] bool Empty() const noexcept {
        return widthCols == 0 || heightBins == 0 || bgraPixels.empty();
    }
};

// Computes integrated EBU R128 LUFS (via AnalyzeAudioBuffer), RMS dBFS,
// and 4x-oversampled cubic-interpolated True-Peak (dBTP).
[[nodiscard]] BufferLoudnessStats ComputeBufferLoudnessStats(const AudioBuffer& buf);

// Computes a log-frequency STFT spectrogram (Hann window, 1024-pt FFT) rendered directly
// into an 8-bit BGRA magma/inferno heatmap texture ready for ID2D1Bitmap upload.
[[nodiscard]] SpectrogramData ComputeSpectrogramHeatmap(
    const AudioBuffer& buf,
    uint32_t maxCols = 512,
    uint32_t heightBins = 96,
    uint8_t alpha = 255);

} // namespace ableton_core
