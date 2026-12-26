#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace ableton_core {

struct BpmKeyMetadata {
    double bpm = 0.0;
    std::wstring musicalKey;  // e.g. L"Am", L"F#m", L"C"
    std::wstring camelotKey;  // e.g. L"8A", L"11A", L"8B"
};

enum class MetadataWriteStatus {
    Written,
    AlreadyUpToDate,
    UnsupportedFormat,
    SkippedEmpty,
    Failed
};

struct MetadataWriteResult {
    MetadataWriteStatus status = MetadataWriteStatus::Failed;
    std::wstring message;

    [[nodiscard]] bool Ok() const noexcept {
        return status == MetadataWriteStatus::Written ||
               status == MetadataWriteStatus::AlreadyUpToDate ||
               status == MetadataWriteStatus::SkippedEmpty;
    }
};

// Losslessly writes BPM and musical key tags into audio file metadata without re-encoding
// and without holding persistent file locks (reads with FILE_SHARE_*, commits via atomic MoveFileExW):
//   - MP3  (.mp3):       ID3v2 TBPM + TKEY frames (preserves all MPEG audio frames & other tags)
//   - WAV  (.wav/.wave): RIFF 'id3 ' chunk with TBPM + TKEY (preserves PCM & all other RIFF chunks)
//   - AIFF (.aiff/.aif): IFF 'ID3 ' chunk with TBPM + TKEY (preserves PCM & all other IFF chunks)
//   - FLAC (.flac):      Vorbis Comment BPM + INITIALKEY (preserves STREAMINFO, pictures, & audio)
// Skips writing completely if matching tags are already present in the file.
[[nodiscard]] MetadataWriteResult WriteBpmKeyMetadataNoLock(
    std::wstring_view filePath,
    const BpmKeyMetadata& tags,
    uint64_t maxFileBytes = 512ULL * 1024ULL * 1024ULL);

} // namespace ableton_core
