#pragma once

#include "ableton_core/audio_analysis.h"
#include "ableton_core/audio_buffer.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct sqlite3;

namespace ableton_core {

struct CachedAlsRow {
    std::wstring filePath;
    uint64_t mtimeTicks = 0;
    uint64_t sizeBytes = 0;
    std::wstring liveVersion;
    double bpm = 0.0;
    std::wstring keySummary;
    uint32_t trackCount = 0;
    uint32_t pluginCount = 0;
    uint32_t missingSampleCount = 0;
    std::wstring summaryText;
};

// Local SQLite3 WAL cache keyed by (file path + last-modified timestamp + file size)
// so browsing large sample directories in Directory Opus never blocks the UI thread.
class MetadataCacheDb {
public:
    MetadataCacheDb() = default;
    ~MetadataCacheDb();

    MetadataCacheDb(const MetadataCacheDb&) = delete;
    MetadataCacheDb& operator=(const MetadataCacheDb&) = delete;

    // Returns default path: %LOCALAPPDATA%\DOpusAbletonSuite\cache.db
    [[nodiscard]] static std::wstring DefaultDatabasePath();

    // Opens (creating directories/schema if needed) in WAL mode.
    bool Open(std::wstring_view dbPath = {});
    void Close() noexcept;
    [[nodiscard]] bool IsOpen() const noexcept { return db_ != nullptr; }

    // Audio metrics cache
    [[nodiscard]] std::optional<AudioAnalysisMetrics> LookupAudio(
        std::wstring_view filePath,
        uint64_t mtimeTicks,
        uint64_t sizeBytes) const;

    bool UpsertAudio(const AudioAnalysisMetrics& metrics);

    // .als summary cache
    [[nodiscard]] std::optional<CachedAlsRow> LookupAls(
        std::wstring_view filePath,
        uint64_t mtimeTicks,
        uint64_t sizeBytes) const;

    bool UpsertAls(const CachedAlsRow& row);

    // Waveform marker cache (persists markers for non-WAV formats or unsaved WAV edits)
    [[nodiscard]] std::vector<AudioMarker> LoadMarkers(std::wstring_view filePath) const;
    bool ReplaceMarkers(std::wstring_view filePath, const std::vector<AudioMarker>& markers);

private:
    bool EnsureSchema();

    sqlite3* db_ = nullptr;
};

} // namespace ableton_core
