#pragma once

#include "ableton_core/audio_buffer.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ableton_core {

struct SliceOptions {
    float thresholdDbfs = -48.0f;
    float minSilenceMs = 150.0f;
    float minSliceMs = 80.0f;
    float padMs = 5.0f;
    bool snapZeroCrossings = true;
    bool applyMicroFades = true;
    std::wstring outputDir; // Empty = same directory as source file
};

struct SliceRegion {
    uint64_t startFrame = 0;
    uint64_t endFrame = 0;
};

struct SliceExportResult {
    bool ok = false;
    std::vector<std::wstring> exportedPaths;
    std::wstring errorMessage;
};

// Detects active audio regions separated by silence below opts.thresholdDbfs
// lasting at least opts.minSilenceMs, discards regions shorter than opts.minSliceMs,
// pads each region by opts.padMs, and optionally snaps boundaries to zero crossings.
[[nodiscard]] std::vector<SliceRegion> DetectSilenceSlices(
    const AudioBuffer& buf,
    const SliceOptions& opts);

// Decodes inputFile without locking, slices by silence, and atomically writes
// numbered 24-bit WAV slices (<stem>_001.wav, <stem>_002.wav, ...).
[[nodiscard]] SliceExportResult BatchSliceFileBySilence(
    std::wstring_view inputFile,
    const SliceOptions& opts);

} // namespace ableton_core
