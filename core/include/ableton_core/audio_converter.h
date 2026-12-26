#pragma once

#include "ableton_core/audio_buffer.h"
#include "ableton_core/audio_metadata.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>

namespace ableton_core {

enum class ConvertFormat {
    Wav,
    Flac,
    Aiff,
    Mp3,
    Ogg
};

enum class PcmBitDepth {
    Int16,
    Int24,
    Int32,
    Float32
};

enum class ChannelMode {
    Keep,
    Mono,
    Stereo
};

enum class Mp3BitrateMode {
    Cbr,
    Vbr
};

struct ConvertOptions {
    ConvertFormat format = ConvertFormat::Wav;
    PcmBitDepth bitDepth = PcmBitDepth::Int24;     // WAV/AIFF: 16/24/32/32f; FLAC: 16/24
    int flacCompressionLevel = 5;                  // 0 (fastest) .. 8 (smallest)
    Mp3BitrateMode mp3BitrateMode = Mp3BitrateMode::Cbr;
    int mp3BitrateKbps = 320;                      // CBR: 128, 192, 256, 320
    int mp3VbrQuality = 2;                         // VBR: 0 (highest) .. 9 (smallest)
    float oggQuality = 0.6f;                       // 0.2 .. 1.0 (higher = better)

    uint32_t targetSampleRate = 0;                 // 0 = Keep original (auto-clamped for MP3 if > 48k)
    ChannelMode channelMode = ChannelMode::Keep;

    bool normalize = false;
    float normalizeTargetDbfs = -0.1f;

    bool useSelectionOnly = false;
    uint64_t selStartFrame = 0;
    uint64_t selEndFrame = 0;

    bool preserveMarkers = true;                   // Writes RIFF cue/labl chunks for WAV
    bool preserveBpmKeyTags = true;                // Writes BPM/Key metadata via WriteBpmKeyMetadataNoLock
    bool overwriteExisting = false;

    std::wstring outputPath;
};

struct ConvertResult {
    bool ok = false;
    bool cancelled = false;
    std::wstring outputPath;
    uint64_t outputBytes = 0;
    uint32_t finalSampleRate = 0;
    uint32_t finalChannels = 0;
    std::wstring message;
};

// Returns canonical lowercase extension with leading dot (e.g. L".wav").
[[nodiscard]] const wchar_t* ConvertFormatExtension(ConvertFormat fmt) noexcept;

// Returns short display label (e.g. L"WAV", L"FLAC", L"AIFF", L"MP3", L"OGG").
[[nodiscard]] const wchar_t* ConvertFormatDisplayName(ConvertFormat fmt) noexcept;

// Maps a file extension on path to a ConvertFormat (defaults to Wav if unrecognized).
[[nodiscard]] ConvertFormat DetectFormatFromExtension(std::wstring_view path) noexcept;

// Builds a default save path in the same directory as sourcePath with targetFormat's extension.
// If avoidCollision is true and the resulting path matches sourcePath (case-insensitive),
// appends L"_converted" before the extension.
[[nodiscard]] std::wstring BuildDefaultConvertedPath(
    std::wstring_view sourcePath,
    ConvertFormat targetFormat,
    bool avoidCollision = true);

// Converts audio buffer (full or selected range) with optional resampling (windowed-sinc
// anti-aliased FIR), channel conversion, peak normalization, format-specific encoding,
// WAV cue marker preservation, and BPM/Key metadata writing.
// Writes to a temporary file first and commits atomically via MoveFileExW.
[[nodiscard]] ConvertResult ConvertAudioFileAtomic(
    const AudioBuffer& buf,
    const ConvertOptions& options,
    const BpmKeyMetadata* optionalTags = nullptr,
    const std::atomic<bool>* cancelFlag = nullptr);

} // namespace ableton_core
