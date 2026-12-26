#include "ableton_core/cache_db.h"

#include <windows.h>
#include <combaseapi.h>
#include <shlobj.h>
#include <sqlite3.h>

#include <algorithm>
#include <cwctype>
#include <memory>
#include <string>

namespace ableton_core {

namespace {

struct StmtDeleter {
    void operator()(sqlite3_stmt* stmt) const noexcept {
        if (stmt != nullptr) {
            ::sqlite3_finalize(stmt);
        }
    }
};

using UniqueStmt = std::unique_ptr<sqlite3_stmt, StmtDeleter>;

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

std::wstring Utf8ToWide(const unsigned char* text, int bytes) {
    if (text == nullptr || bytes <= 0) {
        return {};
    }
    const char* ptr = reinterpret_cast<const char*>(text);
    const int needed = ::MultiByteToWideChar(CP_UTF8, 0, ptr, bytes, nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, ptr, bytes, out.data(), needed);
    return out;
}

std::string NormalizePathKey(std::wstring_view path) {
    std::wstring lower(path);
    for (wchar_t& ch : lower) {
        if (ch == L'/') {
            ch = L'\\';
        } else {
            ch = static_cast<wchar_t>(std::towlower(ch));
        }
    }
    return WideToUtf8(lower);
}

std::wstring GetParentDir(std::wstring_view fullPath) {
    const size_t slash = fullPath.find_last_of(L"\\/");
    return (slash == std::wstring_view::npos) ? std::wstring{} : std::wstring(fullPath.substr(0, slash));
}

} // namespace

MetadataCacheDb::~MetadataCacheDb() {
    Close();
}

std::wstring MetadataCacheDb::DefaultDatabasePath() {
    PWSTR localAppData = nullptr;
    std::wstring dir;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)) && localAppData != nullptr) {
        dir = localAppData;
        ::CoTaskMemFree(localAppData);
    } else {
        wchar_t buf[MAX_PATH]{};
        const DWORD len = ::GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            dir.assign(buf, len);
        }
    }
    if (dir.empty()) {
        return {};
    }
    if (dir.back() != L'\\') {
        dir.push_back(L'\\');
    }
    dir += L"DOpusAbletonSuite";
    ::CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\cache.db";
}

bool MetadataCacheDb::Open(std::wstring_view dbPath) {
    Close();
    std::wstring target = dbPath.empty() ? DefaultDatabasePath() : std::wstring(dbPath);
    if (target.empty()) {
        return false;
    }

    const std::wstring parent = GetParentDir(target);
    if (!parent.empty()) {
        ::CreateDirectoryW(parent.c_str(), nullptr);
    }

    const std::string utf8Path = WideToUtf8(target);
    const int rc = ::sqlite3_open_v2(
        utf8Path.c_str(),
        &db_,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
        nullptr);

    if (rc != SQLITE_OK || db_ == nullptr) {
        Close();
        return false;
    }

    ::sqlite3_busy_timeout(db_, 5000);
    ::sqlite3_exec(db_, "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;", nullptr, nullptr, nullptr);
    return EnsureSchema();
}

void MetadataCacheDb::Close() noexcept {
    if (db_ != nullptr) {
        ::sqlite3_close(db_);
        db_ = nullptr;
    }
}

bool MetadataCacheDb::EnsureSchema() {
    if (db_ == nullptr) {
        return false;
    }

    constexpr const char* kSchemaSql =
        "CREATE TABLE IF NOT EXISTS audio_cache ("
        "  path_key     TEXT PRIMARY KEY,"
        "  mtime_ticks  INTEGER NOT NULL,"
        "  size_bytes   INTEGER NOT NULL,"
        "  bpm          REAL NOT NULL DEFAULT 0,"
        "  musical_key  TEXT NOT NULL DEFAULT '',"
        "  camelot_key  TEXT NOT NULL DEFAULT '',"
        "  lufs         REAL NOT NULL DEFAULT -70,"
        "  peak_dbfs    REAL NOT NULL DEFAULT -144,"
        "  sample_rate  INTEGER NOT NULL DEFAULT 0,"
        "  bit_depth    INTEGER NOT NULL DEFAULT 0,"
        "  channels     INTEGER NOT NULL DEFAULT 0,"
        "  duration_sec REAL NOT NULL DEFAULT 0,"
        "  updated_at   INTEGER NOT NULL DEFAULT (strftime('%s','now'))"
        ");"
        "CREATE TABLE IF NOT EXISTS als_cache ("
        "  path_key      TEXT PRIMARY KEY,"
        "  mtime_ticks   INTEGER NOT NULL,"
        "  size_bytes    INTEGER NOT NULL,"
        "  live_version  TEXT NOT NULL DEFAULT '',"
        "  bpm           REAL NOT NULL DEFAULT 0,"
        "  key_summary   TEXT NOT NULL DEFAULT '',"
        "  track_count   INTEGER NOT NULL DEFAULT 0,"
        "  plugin_count  INTEGER NOT NULL DEFAULT 0,"
        "  missing_count INTEGER NOT NULL DEFAULT 0,"
        "  summary_text  TEXT NOT NULL DEFAULT '',"
        "  updated_at    INTEGER NOT NULL DEFAULT (strftime('%s','now'))"
        ");"
        "CREATE TABLE IF NOT EXISTS file_markers ("
        "  path_key   TEXT NOT NULL,"
        "  idx        INTEGER NOT NULL,"
        "  frame      INTEGER NOT NULL,"
        "  label      TEXT NOT NULL DEFAULT '',"
        "  updated_at INTEGER NOT NULL DEFAULT (strftime('%s','now')),"
        "  PRIMARY KEY (path_key, idx)"
        ");";

    return ::sqlite3_exec(db_, kSchemaSql, nullptr, nullptr, nullptr) == SQLITE_OK;
}

std::optional<AudioAnalysisMetrics> MetadataCacheDb::LookupAudio(
    std::wstring_view filePath,
    uint64_t mtimeTicks,
    uint64_t sizeBytes) const {
    if (db_ == nullptr) {
        return std::nullopt;
    }

    constexpr const char* kSql =
        "SELECT bpm, musical_key, camelot_key, lufs, peak_dbfs, sample_rate, bit_depth, channels, duration_sec "
        "FROM audio_cache WHERE path_key = ?1 AND mtime_ticks = ?2 AND size_bytes = ?3;";

    sqlite3_stmt* rawStmt = nullptr;
    if (::sqlite3_prepare_v2(db_, kSql, -1, &rawStmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    UniqueStmt stmt(rawStmt);

    const std::string key = NormalizePathKey(filePath);
    ::sqlite3_bind_text(stmt.get(), 1, key.c_str(), static_cast<int>(key.size()), SQLITE_TRANSIENT);
    ::sqlite3_bind_int64(stmt.get(), 2, static_cast<sqlite3_int64>(mtimeTicks));
    ::sqlite3_bind_int64(stmt.get(), 3, static_cast<sqlite3_int64>(sizeBytes));

    if (::sqlite3_step(stmt.get()) != SQLITE_ROW) {
        return std::nullopt;
    }

    AudioAnalysisMetrics m;
    m.filePath.assign(filePath);
    m.mtimeTicks = mtimeTicks;
    m.sizeBytes = sizeBytes;
    m.bpm = ::sqlite3_column_double(stmt.get(), 0);
    m.musicalKey = Utf8ToWide(::sqlite3_column_text(stmt.get(), 1), ::sqlite3_column_bytes(stmt.get(), 1));
    m.camelotKey = Utf8ToWide(::sqlite3_column_text(stmt.get(), 2), ::sqlite3_column_bytes(stmt.get(), 2));
    m.integratedLufs = ::sqlite3_column_double(stmt.get(), 3);
    m.peakDbfs = ::sqlite3_column_double(stmt.get(), 4);
    m.sampleRate = static_cast<uint32_t>(::sqlite3_column_int(stmt.get(), 5));
    m.bitDepth = static_cast<uint32_t>(::sqlite3_column_int(stmt.get(), 6));
    m.channels = static_cast<uint32_t>(::sqlite3_column_int(stmt.get(), 7));
    m.durationSeconds = ::sqlite3_column_double(stmt.get(), 8);
    m.hasAsdSidecar = HasAsdSidecar(filePath);
    return m;
}

bool MetadataCacheDb::UpsertAudio(const AudioAnalysisMetrics& m) {
    if (db_ == nullptr) {
        return false;
    }

    constexpr const char* kSql =
        "INSERT INTO audio_cache("
        "  path_key, mtime_ticks, size_bytes, bpm, musical_key, camelot_key, "
        "  lufs, peak_dbfs, sample_rate, bit_depth, channels, duration_sec, updated_at"
        ") VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, strftime('%s','now')) "
        "ON CONFLICT(path_key) DO UPDATE SET "
        "  mtime_ticks=excluded.mtime_ticks, size_bytes=excluded.size_bytes, "
        "  bpm=excluded.bpm, musical_key=excluded.musical_key, camelot_key=excluded.camelot_key, "
        "  lufs=excluded.lufs, peak_dbfs=excluded.peak_dbfs, sample_rate=excluded.sample_rate, "
        "  bit_depth=excluded.bit_depth, channels=excluded.channels, duration_sec=excluded.duration_sec, "
        "  updated_at=strftime('%s','now');";

    sqlite3_stmt* rawStmt = nullptr;
    if (::sqlite3_prepare_v2(db_, kSql, -1, &rawStmt, nullptr) != SQLITE_OK) {
        return false;
    }
    UniqueStmt stmt(rawStmt);

    const std::string key = NormalizePathKey(m.filePath);
    const std::string musKey = WideToUtf8(m.musicalKey);
    const std::string camKey = WideToUtf8(m.camelotKey);

    ::sqlite3_bind_text(stmt.get(), 1, key.c_str(), static_cast<int>(key.size()), SQLITE_TRANSIENT);
    ::sqlite3_bind_int64(stmt.get(), 2, static_cast<sqlite3_int64>(m.mtimeTicks));
    ::sqlite3_bind_int64(stmt.get(), 3, static_cast<sqlite3_int64>(m.sizeBytes));
    ::sqlite3_bind_double(stmt.get(), 4, m.bpm);
    ::sqlite3_bind_text(stmt.get(), 5, musKey.c_str(), static_cast<int>(musKey.size()), SQLITE_TRANSIENT);
    ::sqlite3_bind_text(stmt.get(), 6, camKey.c_str(), static_cast<int>(camKey.size()), SQLITE_TRANSIENT);
    ::sqlite3_bind_double(stmt.get(), 7, m.integratedLufs);
    ::sqlite3_bind_double(stmt.get(), 8, m.peakDbfs);
    ::sqlite3_bind_int(stmt.get(), 9, static_cast<int>(m.sampleRate));
    ::sqlite3_bind_int(stmt.get(), 10, static_cast<int>(m.bitDepth));
    ::sqlite3_bind_int(stmt.get(), 11, static_cast<int>(m.channels));
    ::sqlite3_bind_double(stmt.get(), 12, m.durationSeconds);

    return ::sqlite3_step(stmt.get()) == SQLITE_DONE;
}

std::optional<CachedAlsRow> MetadataCacheDb::LookupAls(
    std::wstring_view filePath,
    uint64_t mtimeTicks,
    uint64_t sizeBytes) const {
    if (db_ == nullptr) {
        return std::nullopt;
    }

    constexpr const char* kSql =
        "SELECT live_version, bpm, key_summary, track_count, plugin_count, missing_count, summary_text "
        "FROM als_cache WHERE path_key = ?1 AND mtime_ticks = ?2 AND size_bytes = ?3;";

    sqlite3_stmt* rawStmt = nullptr;
    if (::sqlite3_prepare_v2(db_, kSql, -1, &rawStmt, nullptr) != SQLITE_OK) {
        return std::nullopt;
    }
    UniqueStmt stmt(rawStmt);

    const std::string key = NormalizePathKey(filePath);
    ::sqlite3_bind_text(stmt.get(), 1, key.c_str(), static_cast<int>(key.size()), SQLITE_TRANSIENT);
    ::sqlite3_bind_int64(stmt.get(), 2, static_cast<sqlite3_int64>(mtimeTicks));
    ::sqlite3_bind_int64(stmt.get(), 3, static_cast<sqlite3_int64>(sizeBytes));

    if (::sqlite3_step(stmt.get()) != SQLITE_ROW) {
        return std::nullopt;
    }

    CachedAlsRow row;
    row.filePath.assign(filePath);
    row.mtimeTicks = mtimeTicks;
    row.sizeBytes = sizeBytes;
    row.liveVersion = Utf8ToWide(::sqlite3_column_text(stmt.get(), 0), ::sqlite3_column_bytes(stmt.get(), 0));
    row.bpm = ::sqlite3_column_double(stmt.get(), 1);
    row.keySummary = Utf8ToWide(::sqlite3_column_text(stmt.get(), 2), ::sqlite3_column_bytes(stmt.get(), 2));
    row.trackCount = static_cast<uint32_t>(::sqlite3_column_int(stmt.get(), 3));
    row.pluginCount = static_cast<uint32_t>(::sqlite3_column_int(stmt.get(), 4));
    row.missingSampleCount = static_cast<uint32_t>(::sqlite3_column_int(stmt.get(), 5));
    row.summaryText = Utf8ToWide(::sqlite3_column_text(stmt.get(), 6), ::sqlite3_column_bytes(stmt.get(), 6));
    return row;
}

bool MetadataCacheDb::UpsertAls(const CachedAlsRow& row) {
    if (db_ == nullptr) {
        return false;
    }

    constexpr const char* kSql =
        "INSERT INTO als_cache("
        "  path_key, mtime_ticks, size_bytes, live_version, bpm, key_summary, "
        "  track_count, plugin_count, missing_count, summary_text, updated_at"
        ") VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, strftime('%s','now')) "
        "ON CONFLICT(path_key) DO UPDATE SET "
        "  mtime_ticks=excluded.mtime_ticks, size_bytes=excluded.size_bytes, "
        "  live_version=excluded.live_version, bpm=excluded.bpm, key_summary=excluded.key_summary, "
        "  track_count=excluded.track_count, plugin_count=excluded.plugin_count, "
        "  missing_count=excluded.missing_count, summary_text=excluded.summary_text, "
        "  updated_at=strftime('%s','now');";

    sqlite3_stmt* rawStmt = nullptr;
    if (::sqlite3_prepare_v2(db_, kSql, -1, &rawStmt, nullptr) != SQLITE_OK) {
        return false;
    }
    UniqueStmt stmt(rawStmt);

    const std::string key = NormalizePathKey(row.filePath);
    const std::string ver = WideToUtf8(row.liveVersion);
    const std::string kSum = WideToUtf8(row.keySummary);
    const std::string sText = WideToUtf8(row.summaryText);

    ::sqlite3_bind_text(stmt.get(), 1, key.c_str(), static_cast<int>(key.size()), SQLITE_TRANSIENT);
    ::sqlite3_bind_int64(stmt.get(), 2, static_cast<sqlite3_int64>(row.mtimeTicks));
    ::sqlite3_bind_int64(stmt.get(), 3, static_cast<sqlite3_int64>(row.sizeBytes));
    ::sqlite3_bind_text(stmt.get(), 4, ver.c_str(), static_cast<int>(ver.size()), SQLITE_TRANSIENT);
    ::sqlite3_bind_double(stmt.get(), 5, row.bpm);
    ::sqlite3_bind_text(stmt.get(), 6, kSum.c_str(), static_cast<int>(kSum.size()), SQLITE_TRANSIENT);
    ::sqlite3_bind_int(stmt.get(), 7, static_cast<int>(row.trackCount));
    ::sqlite3_bind_int(stmt.get(), 8, static_cast<int>(row.pluginCount));
    ::sqlite3_bind_int(stmt.get(), 9, static_cast<int>(row.missingSampleCount));
    ::sqlite3_bind_text(stmt.get(), 10, sText.c_str(), static_cast<int>(sText.size()), SQLITE_TRANSIENT);

    return ::sqlite3_step(stmt.get()) == SQLITE_DONE;
}

std::vector<AudioMarker> MetadataCacheDb::LoadMarkers(std::wstring_view filePath) const {
    std::vector<AudioMarker> result;
    if (db_ == nullptr || filePath.empty()) {
        return result;
    }

    constexpr const char* kSql =
        "SELECT frame, label FROM file_markers WHERE path_key = ?1 ORDER BY frame ASC, idx ASC;";

    sqlite3_stmt* rawStmt = nullptr;
    if (::sqlite3_prepare_v2(db_, kSql, -1, &rawStmt, nullptr) != SQLITE_OK) {
        return result;
    }
    UniqueStmt stmt(rawStmt);

    const std::string key = NormalizePathKey(filePath);
    ::sqlite3_bind_text(stmt.get(), 1, key.c_str(), static_cast<int>(key.size()), SQLITE_TRANSIENT);

    while (::sqlite3_step(stmt.get()) == SQLITE_ROW) {
        const sqlite3_int64 rawFrame = ::sqlite3_column_int64(stmt.get(), 0);
        if (rawFrame < 0) {
            continue;
        }
        AudioMarker m;
        m.frame = static_cast<uint64_t>(rawFrame);
        m.label = Utf8ToWide(::sqlite3_column_text(stmt.get(), 1), ::sqlite3_column_bytes(stmt.get(), 1));
        if (m.label.empty()) {
            m.label = L"M" + std::to_wstring(result.size() + 1);
        }
        result.push_back(std::move(m));
    }
    return result;
}

bool MetadataCacheDb::ReplaceMarkers(
    std::wstring_view filePath,
    const std::vector<AudioMarker>& markers) {
    if (db_ == nullptr || filePath.empty()) {
        return false;
    }

    if (::sqlite3_exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        return false;
    }

    const std::string key = NormalizePathKey(filePath);
    bool ok = true;

    {
        constexpr const char* kDelSql = "DELETE FROM file_markers WHERE path_key = ?1;";
        sqlite3_stmt* rawDel = nullptr;
        if (::sqlite3_prepare_v2(db_, kDelSql, -1, &rawDel, nullptr) != SQLITE_OK) {
            ok = false;
        } else {
            UniqueStmt delStmt(rawDel);
            ::sqlite3_bind_text(delStmt.get(), 1, key.c_str(), static_cast<int>(key.size()), SQLITE_TRANSIENT);
            ok = (::sqlite3_step(delStmt.get()) == SQLITE_DONE);
        }
    }

    if (ok && !markers.empty()) {
        constexpr const char* kInsSql =
            "INSERT INTO file_markers(path_key, idx, frame, label, updated_at) "
            "VALUES (?1, ?2, ?3, ?4, strftime('%s','now'));";
        sqlite3_stmt* rawIns = nullptr;
        if (::sqlite3_prepare_v2(db_, kInsSql, -1, &rawIns, nullptr) != SQLITE_OK) {
            ok = false;
        } else {
            UniqueStmt insStmt(rawIns);
            for (size_t i = 0; i < markers.size(); ++i) {
                ::sqlite3_reset(insStmt.get());
                ::sqlite3_clear_bindings(insStmt.get());
                const std::string utf8Label = WideToUtf8(markers[i].label);
                ::sqlite3_bind_text(insStmt.get(), 1, key.c_str(), static_cast<int>(key.size()), SQLITE_TRANSIENT);
                ::sqlite3_bind_int(insStmt.get(), 2, static_cast<int>(i));
                ::sqlite3_bind_int64(insStmt.get(), 3, static_cast<sqlite3_int64>(markers[i].frame));
                ::sqlite3_bind_text(insStmt.get(), 4, utf8Label.c_str(), static_cast<int>(utf8Label.size()), SQLITE_TRANSIENT);
                if (::sqlite3_step(insStmt.get()) != SQLITE_DONE) {
                    ok = false;
                    break;
                }
            }
        }
    }

    if (ok) {
        ok = (::sqlite3_exec(db_, "COMMIT;", nullptr, nullptr, nullptr) == SQLITE_OK);
    } else {
        ::sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
    }
    return ok;
}

} // namespace ableton_core
