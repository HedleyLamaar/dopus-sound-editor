#pragma once

#include "ableton_core/audio_buffer.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace ableton_core {

struct DspResult {
    std::shared_ptr<const AudioBuffer> buffer;
    std::wstring message;

    [[nodiscard]] bool Ok() const noexcept { return buffer != nullptr; }
};

struct SplitStereoResult {
    bool ok = false;
    std::wstring leftPath;
    std::wstring rightPath;
    std::wstring errorMessage;
};

// Snaps a frame index to the nearest zero-crossing within +/- searchRadiusFrames
// (evaluating the mono sum across channels so stereo crossings align cleanly).
[[nodiscard]] uint64_t SnapToZeroCrossing(
    const AudioBuffer& buf,
    uint64_t targetFrame,
    uint32_t searchRadiusFrames = 256) noexcept;

// Shrinks [startFrame, endFrame) inward past leading/trailing silence below
// thresholdDbfs to tight non-silent audio bounds, then aligns both edges to
// clean zero-crossings (walking outward from the audio edge to preserve attack
// transients and release tails). Returns false if the range has no audible
// signal or snapping would collapse the range.
[[nodiscard]] bool SnapSelectionToAudioBounds(
    const AudioBuffer& buf,
    uint64_t& startFrame,
    uint64_t& endFrame,
    float thresholdDbfs = -48.0f,
    uint32_t zeroCrossRadiusFrames = 256) noexcept;

// Crops audio to [startFrame, endFrame).
[[nodiscard]] DspResult DspTrimToSelection(
    const AudioBuffer& buf,
    uint64_t startFrame,
    uint64_t endFrame);

// Strips leading and trailing silence below thresholdDbfs, keeping padMs of safety margin
// and aligning boundaries to zero-crossings.
[[nodiscard]] DspResult DspStripSilence(
    const AudioBuffer& buf,
    float thresholdDbfs = -48.0f,
    float padMs = 5.0f);

// Applies fixed gainDb [-48.0, +48.0] over [startFrame, endFrame) (or full buffer if endFrame == 0).
[[nodiscard]] DspResult DspApplyGain(
    const AudioBuffer& buf,
    float gainDb,
    uint64_t startFrame = 0,
    uint64_t endFrame = 0);

// Peak-normalizes [startFrame, endFrame) (or full buffer if endFrame == 0) to targetDbfs.
[[nodiscard]] DspResult DspNormalizePeak(
    const AudioBuffer& buf,
    float targetDbfs = -0.1f,
    uint64_t startFrame = 0,
    uint64_t endFrame = 0);

// Removes per-channel DC offset over [startFrame, endFrame) (or full buffer if endFrame == 0).
[[nodiscard]] DspResult DspRemoveDcOffset(
    const AudioBuffer& buf,
    uint64_t startFrame = 0,
    uint64_t endFrame = 0);

// Sums multi-channel audio down to a single mono channel.
[[nodiscard]] DspResult DspSumToMono(const AudioBuffer& buf);

// Reverses frame order over [startFrame, endFrame) (or full buffer if endFrame == 0).
[[nodiscard]] DspResult DspReverse(
    const AudioBuffer& buf,
    uint64_t startFrame = 0,
    uint64_t endFrame = 0);

// Applies raised-cosine micro fade-in and fade-out to [startFrame, endFrame) (or full buffer).
[[nodiscard]] DspResult DspApplyMicroFades(
    const AudioBuffer& buf,
    float fadeMs = 3.0f,
    uint64_t startFrame = 0,
    uint64_t endFrame = 0);

// Writes a slice [startFrame, endFrame) (or full buffer if endFrame == 0) to a 24-bit PCM WAV file.
// Uses atomic temp-file + MoveFileExW replacement so Directory Opus / Ableton never sees partial writes.
[[nodiscard]] bool SaveAudioWavAtomic(
    const AudioBuffer& buf,
    std::wstring_view targetPath,
    std::wstring& outError,
    uint64_t startFrame = 0,
    uint64_t endFrame = 0,
    bool applyMicroFades = false);

// Exports stereo/multi-channel audio into dual-mono files (<stem>_L.wav and <stem>_R.wav)
// in the same directory as buf.filePath (or targetDir if specified).
[[nodiscard]] SplitStereoResult SplitStereoToDualMonoFiles(
    const AudioBuffer& buf,
    std::wstring_view targetDir = {});

struct MarkerSliceExportResult {
    bool ok = false;
    std::vector<std::wstring> exportedPaths;
    std::wstring errorMessage;
};

// Splits audio at placed marker positions into numbered 24-bit WAV slices
// (<stem>_m01_<label>.wav ...) in the same directory as buf.filePath (or targetDir).
[[nodiscard]] MarkerSliceExportResult ExportSlicesFromMarkers(
    const AudioBuffer& buf,
    bool snapZeroCrossings = true,
    float fadeMs = 2.0f,
    std::wstring_view targetDir = {});

// Renders a bounce slice into %TEMP%\DOpusAbletonSlices\ ready for OLE DoDragDrop (CF_HDROP)
// into Ableton Live 12. Returns the full path to the bounced .wav file, or empty on failure.
[[nodiscard]] std::wstring BounceSelectionToTempWav(
    const AudioBuffer& buf,
    uint64_t startFrame,
    uint64_t endFrame,
    bool applyMicroFades,
    std::wstring& outError,
    std::wstring_view tagSuffix = {});

// Removes old temporary bounce files from %TEMP%\DOpusAbletonSlices\ (keeps recent ones).
void CleanupOldTempBounces(uint32_t maxAgeHours = 24) noexcept;

} // namespace ableton_core
