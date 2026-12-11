#include "cache.h"
#include "config.h"
#include "util.h"
#include "image_loader.h"
#include "error_db.h"
#include <filesystem>
#include <algorithm>
#include <cstring>
#include <cstdio>
#include <climits>
#include <format>
#include <unordered_set>

namespace {
int check_cache_integrity(sqlite3* db) {
    sqlite3_stmt* stmt = nullptr;
    int result = sqlite3_prepare_v2(db, "PRAGMA quick_check(1)", -1, &stmt, nullptr);
    if (result == SQLITE_OK) {
        result = sqlite3_step(stmt);
        if (result == SQLITE_ROW) {
            const auto* value = sqlite3_column_text(stmt, 0);
            result = !value ? SQLITE_ERROR :
                     std::strcmp(reinterpret_cast<const char*>(value), "ok") == 0
                         ? SQLITE_OK : SQLITE_CORRUPT;
        }
    }
    sqlite3_finalize(stmt);
    return result & 0xff;
}
}

bool CacheManager::open(const std::string& dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        g_logger.error("CacheManager: Failed to create directories {}: {}", dir, ec.message());
        trigger_error(413);
        return false;
    }

    const std::string path = dir + "/cache.db";
    const auto connect = [&] {
        constexpr int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_NOFOLLOW;
        if (sqlite3_open_v2(path.c_str(), &db, flags, nullptr) != SQLITE_OK) {
            close();
            trigger_error(413);
            return false;
        }
        sqlite3_busy_timeout(db, 5000);
        return true;
    };

    bool fresh_database = !std::filesystem::exists(path, ec) && !ec;
    if (!connect()) return false;
    const int integrity = check_cache_integrity(db);
    if (integrity != SQLITE_OK) {
        g_logger.warn("Cache check failed (SQLite {}).", integrity);
        close();
        if (integrity != SQLITE_CORRUPT && integrity != SQLITE_NOTADB) return false;
        trigger_error(401);
        g_logger.warn("Cache database is corrupt. Rebuilding the media index.");
        for (const auto* suffix : {"", "-wal", "-shm"}) {
            std::filesystem::remove(path + suffix, ec);
            if (ec) {
                g_logger.error("CacheManager: Could not remove a corrupt cache file: {}", ec.message());
                return false;
            }
        }
        if (!connect()) return false;
        fresh_database = true;
    }
    if (fresh_database) sqlite3_exec(db, "PRAGMA auto_vacuum=INCREMENTAL", nullptr, nullptr, nullptr);

    char* err = nullptr;
    if (sqlite3_exec(db, "PRAGMA journal_mode=WAL;", nullptr, nullptr, &err) != SQLITE_OK) {
        g_logger.warn("Failed to set WAL mode: {}", err ? err : "unknown");
        if (err) sqlite3_free(err);
        close();
        return false;
    }
    if (sqlite3_exec(db, "PRAGMA synchronous=NORMAL;", nullptr, nullptr, &err) != SQLITE_OK) {
        g_logger.warn("Failed to set synchronous=NORMAL: {}", err ? err : "unknown");
        if (err) sqlite3_free(err);
        close();
        return false;
    }
    long long mmap_val = 0;
    {
        std::shared_lock lk(g_config_mtx);
        mmap_val = (long long)g_cfg.cache_mmap_size;
    }
    std::string mmap_sql = std::format("PRAGMA mmap_size={}", mmap_val);
    if (sqlite3_exec(db, mmap_sql.c_str(), nullptr, nullptr, &err) != SQLITE_OK) {
        g_logger.warn("Failed to set mmap_size={}: {}", mmap_val, err ? err : "unknown");
        if (err) sqlite3_free(err);
    }

    if (sqlite3_exec(db,
        "CREATE TABLE IF NOT EXISTS cache ("
        "path TEXT PRIMARY KEY, type TEXT, w INT, h INT, duration REAL, "
    "framerate REAL DEFAULT 0, "
        "exif INT, bad INT DEFAULT 0, last_shown INTEGER DEFAULT 0, timestamp INTEGER DEFAULT 0, is_camera INT DEFAULT -1, creation_time INTEGER DEFAULT 0, preprocessed INT DEFAULT 0"
        ")", nullptr, nullptr, &err) != SQLITE_OK) {
    [[unlikely]]
        trigger_error(407); // E407: SQLITE_MIGRATION_FAILED
        if (err) sqlite3_free(err);
        close();
        return false;
    }

    // Existing databases keep their rows and cooldowns when new columns are added.
    std::unordered_set<std::string> columns;
    sqlite3_stmt* schema = nullptr;
    int schema_result = sqlite3_prepare_v2(db, "PRAGMA table_info(cache)", -1, &schema, nullptr);
    if (schema_result == SQLITE_OK) {
        while ((schema_result = sqlite3_step(schema)) == SQLITE_ROW) {
            if (const auto* name = sqlite3_column_text(schema, 1))
                columns.emplace(reinterpret_cast<const char*>(name));
        }
    }
    sqlite3_finalize(schema);

    const auto migrate = [&](const char* name, const char* definition) {
        if (columns.contains(name)) return true;
        const auto sql = std::format("ALTER TABLE cache ADD COLUMN {} {}", name, definition);
        return sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
    };
    if (schema_result != SQLITE_DONE ||
        !migrate("framerate", "REAL DEFAULT 0") ||
        !migrate("last_shown", "INTEGER DEFAULT 0") ||
        !migrate("bad", "INT DEFAULT 0") ||
        !migrate("timestamp", "INTEGER DEFAULT 0") ||
        !migrate("is_camera", "INT DEFAULT -1") ||
        !migrate("creation_time", "INTEGER DEFAULT 0") ||
        !migrate("preprocessed", "INT DEFAULT 0") ||
        !migrate("lat", "REAL DEFAULT 0.0") ||
        !migrate("lon", "REAL DEFAULT 0.0") ||
        !migrate("has_gps", "INT DEFAULT 0")) {
        g_logger.error("Cache migration failed: {}", sqlite3_errmsg(db));
        trigger_error(407);
        close();
        return false;
    }

    if (sqlite3_exec(db,
        "CREATE INDEX IF NOT EXISTS idx_cache_needs_preprocess ON cache(path, type) "
        "WHERE bad = 0 AND preprocessed = 0; PRAGMA journal_size_limit=1048576;",
        nullptr, nullptr, nullptr) != SQLITE_OK) {
        g_logger.error("Cache preprocess index setup failed: {}", sqlite3_errmsg(db));
        close();
        return false;
    }

    sqlite3_finalize(stmt_upsert); stmt_upsert = nullptr;
    sqlite3_finalize(stmt_load); stmt_load = nullptr;
    sqlite3_finalize(stmt_mark); stmt_mark = nullptr;

    if (sqlite3_prepare_v2(db,
        "INSERT INTO cache (path, type, w, h, exif, duration, framerate, bad, last_shown, timestamp, is_camera, creation_time, preprocessed, lat, lon, has_gps) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(path) DO UPDATE SET "
        "type=excluded.type, w=excluded.w, h=excluded.h, exif=excluded.exif, "
        "duration=excluded.duration, framerate=excluded.framerate, "
        "bad=CASE WHEN excluded.bad!=0 THEN 1 "
        "         WHEN excluded.timestamp!=0 AND cache.timestamp!=0 AND cache.timestamp!=excluded.timestamp THEN 0 "
        "         ELSE cache.bad END, "
        "last_shown=MAX(COALESCE(cache.last_shown, 0), excluded.last_shown), "
        "timestamp=CASE WHEN excluded.timestamp=0 THEN cache.timestamp ELSE excluded.timestamp END, "
        "is_camera=excluded.is_camera, creation_time=excluded.creation_time, "
        "preprocessed=CASE WHEN excluded.bad=0 AND cache.bad=1 AND (excluded.timestamp=0 OR cache.timestamp=0 OR cache.timestamp=excluded.timestamp) "
        "                  THEN cache.preprocessed ELSE excluded.preprocessed END, "
        "lat=excluded.lat, lon=excluded.lon, has_gps=excluded.has_gps "
        "WHERE (cache.type, cache.w, cache.h, cache.exif, cache.duration, cache.framerate, cache.bad, "
        "COALESCE(cache.last_shown, 0), cache.timestamp, cache.is_camera, cache.creation_time, cache.preprocessed, "
        "cache.lat, cache.lon, cache.has_gps) IS NOT "
        "(excluded.type, excluded.w, excluded.h, excluded.exif, excluded.duration, excluded.framerate, "
        "CASE WHEN excluded.bad!=0 THEN 1 WHEN excluded.timestamp!=0 AND cache.timestamp!=0 AND cache.timestamp!=excluded.timestamp THEN 0 ELSE cache.bad END, "
        "MAX(COALESCE(cache.last_shown, 0), excluded.last_shown), "
        "CASE WHEN excluded.timestamp=0 THEN cache.timestamp ELSE excluded.timestamp END, "
        "excluded.is_camera, excluded.creation_time, "
        "CASE WHEN excluded.bad=0 AND cache.bad=1 AND (excluded.timestamp=0 OR cache.timestamp=0 OR cache.timestamp=excluded.timestamp) THEN cache.preprocessed ELSE excluded.preprocessed END, "
        "excluded.lat, excluded.lon, excluded.has_gps)",
        -1, &stmt_upsert, nullptr) != SQLITE_OK) {
    [[unlikely]]
        trigger_error(410); // E410: SQLITE_PREPARE_STMT_FAIL
        close();
        return false;
    }

    if (sqlite3_prepare_v2(db,
        "SELECT w, h, duration, framerate, exif, bad, last_shown, timestamp, is_camera, creation_time, lat, lon, has_gps FROM cache WHERE path = ?",
        -1, &stmt_load, nullptr) != SQLITE_OK) {
        g_logger.error("Failed to prepare load statement.");
        close();
        return false;
    }

    if (sqlite3_prepare_v2(db,
        "UPDATE cache SET last_shown = ?1 WHERE path = ?2 AND (last_shown IS NULL OR last_shown < ?1)",
        -1, &stmt_mark, nullptr) != SQLITE_OK) {
        g_logger.error("Failed to prepare mark statement.");
        close();
        return false;
    }

    seed_error_catalog();

    return true;
}

void CacheManager::close() {
    std::lock_guard lock(db_mutex);
    flush_shown_locked();
    if (!pending_shown.empty()) {
        g_logger.warn("Cache closed with {} unwritten playback timestamps.", pending_shown.size());
        pending_shown.clear();
    }
    if (stmt_upsert) { sqlite3_finalize(stmt_upsert); stmt_upsert = nullptr; }
    if (stmt_load) { sqlite3_finalize(stmt_load); stmt_load = nullptr; }
    if (stmt_mark) { sqlite3_finalize(stmt_mark); stmt_mark = nullptr; }
    if (db) {
        if (sqlite3_get_autocommit(db)) {
            sqlite3_exec(db, "PRAGMA incremental_vacuum(64)", nullptr, nullptr, nullptr);
            sqlite3_wal_checkpoint_v2(db, nullptr, SQLITE_CHECKPOINT_TRUNCATE, nullptr, nullptr);
        }
        sqlite3_close_v2(db);
        db = nullptr;
    }
}


void CacheManager::mark_corrupt(const std::string& path,
                                const std::string& code,
                                const std::string& message) {
    std::lock_guard<std::mutex> lock(db_mutex);
    if (!db) return;

    // Create table if not exists
    sqlite3_exec(db, R"(
        CREATE TABLE IF NOT EXISTS corrupt_files (
            path TEXT PRIMARY KEY,
            error_code TEXT,
            error_message TEXT,
            first_seen TEXT,
            last_seen TEXT,
            retry_count INTEGER DEFAULT 0
        );
    )", nullptr, nullptr, nullptr);

    const char* sql = R"(
        INSERT INTO corrupt_files(path, error_code, error_message, first_seen, last_seen, retry_count)
        VALUES(?, ?, ?, datetime('now'), datetime('now'), 0)
        ON CONFLICT(path) DO UPDATE SET
            error_code = excluded.error_code,
            error_message = excluded.error_message,
            last_seen = datetime('now'),
            retry_count = retry_count + 1;
    )";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, path.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2, code.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, message.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }
}

void CacheManager::clear_quarantine() {
    std::lock_guard<std::mutex> lock(db_mutex);
    if (!db) return;
    sqlite3_exec(db, "DELETE FROM corrupt_files;", nullptr, nullptr, nullptr);
}

size_t CacheManager::prune_missing(const std::vector<MediaItem>& live) {
    if (live.empty()) return 0;
    std::lock_guard<std::mutex> lock(db_mutex);
    if (!db) return 0;

    sqlite3_int64 total = 0;
    {
        sqlite3_stmt* st = nullptr;
        bool counted = false;
        if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM cache", -1, &st, nullptr) == SQLITE_OK &&
            sqlite3_step(st) == SQLITE_ROW) {
            total = sqlite3_column_int64(st, 0);
            counted = true;
        }
        if (st) sqlite3_finalize(st);
        if (!counted) return 0;
    }
    // Safety net: a scan that returned <5% of the known rows is almost certainly a
    // degraded NAS mount, not a real library change. Never wipe the cache on that.
    if (total > 0 && static_cast<sqlite3_int64>(live.size()) * 20 < total) {
        g_logger.warn("CACHE: prune skipped - scan returned {} items vs {} cached rows (suspected partial scan)", live.size(), total);
        return 0;
    }

    // A savepoint also works inside an existing transaction. Never continue to
    // DELETE after a failed insert (disk full, interrupt, etc.): that would turn
    // an incomplete live set into deletion of valid cooldown history.
    if (sqlite3_exec(db, "SAVEPOINT prune_cache", nullptr, nullptr, nullptr) != SQLITE_OK) {
        g_logger.warn("CACHE: cannot start prune: {}", sqlite3_errmsg(db));
        return 0;
    }
    auto rollback = [&] {
        g_logger.warn("CACHE: prune rolled back: {}", sqlite3_errmsg(db));
        sqlite3_exec(db, "ROLLBACK TO prune_cache; RELEASE prune_cache", nullptr, nullptr, nullptr);
        return size_t{0};
    };
    if (sqlite3_exec(db, "CREATE TEMP TABLE IF NOT EXISTS live_paths (path TEXT PRIMARY KEY); DELETE FROM live_paths;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        return rollback();
    }
    sqlite3_stmt* ins = nullptr;
    if (sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO live_paths(path) VALUES(?)", -1, &ins, nullptr) != SQLITE_OK) {
        return rollback();
    }
    bool inserted = true;
    for (const auto& mi : live) {
        if (sqlite3_bind_text(ins, 1, mi.path.c_str(), -1, SQLITE_TRANSIENT) != SQLITE_OK ||
            sqlite3_step(ins) != SQLITE_DONE) {
            inserted = false;
            break;
        }
        sqlite3_reset(ins);
    }
    sqlite3_finalize(ins);
    if (!inserted) return rollback();
    if (sqlite3_exec(db, "DELETE FROM cache WHERE path NOT IN (SELECT path FROM live_paths)", nullptr, nullptr, nullptr) != SQLITE_OK) {
        return rollback();
    }
    size_t removed = static_cast<size_t>(sqlite3_changes(db));
    if (sqlite3_exec(db, "DROP TABLE live_paths; RELEASE prune_cache", nullptr, nullptr, nullptr) != SQLITE_OK) {
        return rollback();
    }
    if (removed > 0) {
        if (sqlite3_get_autocommit(db)) {
            sqlite3_exec(db, "PRAGMA wal_checkpoint(TRUNCATE)", nullptr, nullptr, nullptr);
        }
        g_logger.info("CACHE: pruned {} rows missing from disk ({} kept)", removed, live.size());
    }
    return removed;
}

CacheManager::~CacheManager() {
    close();
}

bool CacheManager::load_cached(MediaItem& mi) {
    std::lock_guard<std::mutex> lk(db_mutex);
    if (!stmt_load) return false;
    bool found = false;
    sqlite3_bind_text(stmt_load, 1, mi.path.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt_load) == SQLITE_ROW) {
        mi.last_shown = sqlite3_column_int64(stmt_load, 6);
        if (const auto shown = pending_shown.find(mi.path); shown != pending_shown.end())
            mi.last_shown = std::max(mi.last_shown, shown->second);
        const auto modified = sqlite3_column_int64(stmt_load, 7);
        const bool same_file = mi.modified_time == 0 || mi.modified_time == modified;
        if (same_file) {
            int64_t col_w = sqlite3_column_int64(stmt_load, 0);
            int64_t col_h = sqlite3_column_int64(stmt_load, 1);
            mi.width      = (int)std::min(col_w, (int64_t)INT_MAX);
            mi.height     = (int)std::min(col_h, (int64_t)INT_MAX);
            mi.duration   = sqlite3_column_double(stmt_load, 2);
            mi.framerate        = sqlite3_column_double(stmt_load, 3);
            mi.exif_rotation = sqlite3_column_int(stmt_load, 4);
            int bad = sqlite3_column_int(stmt_load, 5);
            mi.modified_time = modified;
            mi.is_camera  = sqlite3_column_int(stmt_load, 8);
            mi.creation_time = sqlite3_column_int64(stmt_load, 9);
            mi.latitude   = sqlite3_column_double(stmt_load, 10);
            mi.longitude  = sqlite3_column_double(stmt_load, 11);
            mi.has_gps    = (sqlite3_column_int(stmt_load, 12) != 0);
            found = bad == 0;
        }
    }
    sqlite3_reset(stmt_load);
    sqlite3_clear_bindings(stmt_load);
    return found;
}

namespace {

bool report_cache_write(int result) {
    if (result == SQLITE_OK) {
        clear_error(402);
        clear_error(408);
        return true;
    }
    trigger_error(result == SQLITE_BUSY || result == SQLITE_LOCKED ? 402 : 408);
    g_logger.error("Cache write failed (SQLite {}).", result);
    return false;
}

} // namespace

int CacheManager::upsert_locked(const MediaItem& mi, int bad, int preprocessed) {
    // Playlist copies expose pending cooldowns immediately, but metadata writes
    // should leave those timestamps for the playback history batch.
    const auto shown = pending_shown.find(mi.path);
    const int64_t last_shown = shown != pending_shown.end() && mi.last_shown <= shown->second
        ? 0 : mi.last_shown;
    const int bindings[] = {
        sqlite3_bind_text(stmt_upsert, 1, mi.path.c_str(), -1, SQLITE_TRANSIENT),
        sqlite3_bind_text(stmt_upsert, 2, mi.type.c_str(), -1, SQLITE_TRANSIENT),
        sqlite3_bind_int64(stmt_upsert, 3, mi.width),
        sqlite3_bind_int64(stmt_upsert, 4, mi.height),
        sqlite3_bind_int(stmt_upsert, 5, mi.exif_rotation),
        sqlite3_bind_double(stmt_upsert, 6, mi.duration),
        sqlite3_bind_double(stmt_upsert, 7, mi.framerate),
        sqlite3_bind_int(stmt_upsert, 8, bad),
        sqlite3_bind_int64(stmt_upsert, 9, last_shown),
        sqlite3_bind_int64(stmt_upsert, 10, mi.modified_time),
        sqlite3_bind_int(stmt_upsert, 11, mi.is_camera),
        sqlite3_bind_int64(stmt_upsert, 12, mi.creation_time),
        sqlite3_bind_int(stmt_upsert, 13, preprocessed),
        sqlite3_bind_double(stmt_upsert, 14, mi.latitude),
        sqlite3_bind_double(stmt_upsert, 15, mi.longitude),
        sqlite3_bind_int(stmt_upsert, 16, mi.has_gps ? 1 : 0),
    };
    int result = SQLITE_OK;
    for (const int binding : bindings) {
        if (binding == SQLITE_OK) continue;
        result = binding;
        break;
    }
    if (result == SQLITE_OK) {
        result = sqlite3_step(stmt_upsert);
        if (result == SQLITE_DONE) result = SQLITE_OK;
    }
    sqlite3_reset(stmt_upsert);
    sqlite3_clear_bindings(stmt_upsert);
    return result;
}

void CacheManager::upsert(const MediaItem& mi, int bad, int preprocessed) {
    std::lock_guard lock(db_mutex);
    if (stmt_upsert) report_cache_write(upsert_locked(mi, bad, preprocessed));
}

bool CacheManager::upsert_batch(std::span<const MediaItem> items, int preprocessed,
                                std::span<const std::string> completed_without_metadata) {
    if (items.empty() && completed_without_metadata.empty()) return true;
    std::lock_guard lock(db_mutex);
    if (!db || (!items.empty() && !stmt_upsert)) return false;

    int result = sqlite3_exec(db, "SAVEPOINT metadata_batch", nullptr, nullptr, nullptr);
    if (result != SQLITE_OK) return report_cache_write(result);
    for (const auto& item : items) {
        result = upsert_locked(item, 0, preprocessed);
        if (result != SQLITE_OK) break;
    }
    if (result == SQLITE_OK && !completed_without_metadata.empty()) {
        sqlite3_stmt* statement = nullptr;
        result = sqlite3_prepare_v2(db,
            "UPDATE cache SET preprocessed = 1 WHERE path = ? AND preprocessed = 0 AND bad = 0",
            -1, &statement, nullptr);
        if (result == SQLITE_OK) {
            for (const auto& path : completed_without_metadata) {
                result = sqlite3_bind_text(statement, 1, path.c_str(), -1, SQLITE_TRANSIENT);
                if (result == SQLITE_OK) result = sqlite3_step(statement);
                sqlite3_reset(statement);
                sqlite3_clear_bindings(statement);
                if (result != SQLITE_DONE) break;
                result = SQLITE_OK;
            }
        }
        sqlite3_finalize(statement);
    }
    if (result == SQLITE_OK) {
        result = sqlite3_exec(db, "RELEASE metadata_batch", nullptr, nullptr, nullptr);
    }
    if (result != SQLITE_OK) {
        sqlite3_exec(db, "ROLLBACK TO metadata_batch; RELEASE metadata_batch", nullptr, nullptr, nullptr);
    }
    return report_cache_write(result);
}

namespace {

constexpr auto playback_history_interval = std::chrono::minutes(5);
constexpr size_t playback_history_limit = 512;

} // namespace

void CacheManager::mark_shown(const std::string& path) {
    std::lock_guard lock(db_mutex);
    if (!stmt_mark) return;
    const auto timestamp = static_cast<int64_t>(std::time(nullptr));
    if (const auto item = pending_shown.find(path); item != pending_shown.end()) {
        item->second = std::max(item->second, timestamp);
        return;
    }
    if (pending_shown.size() >= playback_history_limit) flush_shown_locked();
    if (pending_shown.size() >= playback_history_limit) return;
    if (pending_shown.empty()) shown_due = std::chrono::steady_clock::now() + playback_history_interval;
    pending_shown.emplace(path, timestamp);
}

void CacheManager::flush_shown() {
    std::unique_lock lock(db_mutex, std::try_to_lock);
    if (lock && !pending_shown.empty() && std::chrono::steady_clock::now() >= shown_due) flush_shown_locked();
}

void CacheManager::flush_shown_locked() {
    if (pending_shown.empty() || !stmt_mark || !db || !sqlite3_get_autocommit(db)) return;
    // A successful flush clears the batch. An I/O failure gets a shorter retry.
    shown_due = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    int result = sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr);
    if (result == SQLITE_OK) {
        for (const auto& [path, timestamp] : pending_shown) {
            result = sqlite3_bind_int64(stmt_mark, 1, timestamp);
            if (result == SQLITE_OK) result = sqlite3_bind_text(stmt_mark, 2, path.c_str(), -1, SQLITE_TRANSIENT);
            if (result == SQLITE_OK) result = sqlite3_step(stmt_mark);
            sqlite3_reset(stmt_mark);
            sqlite3_clear_bindings(stmt_mark);
            if (result != SQLITE_DONE) break;
        }
        if (result == SQLITE_DONE) result = sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr);
        if (result != SQLITE_OK) sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    }
    if (result == SQLITE_OK) {
        pending_shown.clear();
        clear_error(402);
        clear_error(408);
    } else {
        trigger_error(result == SQLITE_BUSY || result == SQLITE_LOCKED ? 402 : 408);
    }
}

void CacheManager::mark_bad(const std::string& filepath) {
    g_logger.info("[TRACE] CacheManager::mark_bad path={}", filepath.c_str());
    std::lock_guard<std::mutex> lk(db_mutex);
    if (!db) return;
    const char* sql = "UPDATE cache SET bad = 1 WHERE path = ?;";
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, filepath.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }
}

void CacheManager::reset_all_cooldowns() {
    std::lock_guard<std::mutex> lk(db_mutex);
    if (!db) return;
    char* err = nullptr;
    int rc = sqlite3_exec(db, "UPDATE cache SET last_shown = 0;", nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        g_logger.error("Failed to reset shown history cooldowns: {}", err ? err : "unknown error");
        if (err) sqlite3_free(err);
    } else {
        pending_shown.clear();
        g_logger.info("Successfully reset shown history cooldowns inside database.");
    }
}

void CacheManager::seed_error_catalog() {
    std::lock_guard<std::mutex> lk(db_mutex);
    if (!db) return;

    char* err = nullptr;
    if (sqlite3_exec(db,
        "CREATE TABLE IF NOT EXISTS error_catalog ("
        "code TEXT PRIMARY KEY, title TEXT, description TEXT, recovery TEXT"
        ");", nullptr, nullptr, &err) != SQLITE_OK) {
        g_logger.error("Failed to create error_catalog table: {}", err ? err : "unknown");
        if (err) sqlite3_free(err);
        return;
    }

    const auto seeds = get_all_error_seeds();
    int existing_count = -1;
    sqlite3_stmt* check_stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM error_catalog;", -1, &check_stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(check_stmt) == SQLITE_ROW) {
            existing_count = sqlite3_column_int(check_stmt, 0);
        }
        sqlite3_finalize(check_stmt);
    }
    if (existing_count == static_cast<int>(seeds.size())) {
        return;
    }

    if (sqlite3_exec(db, "SAVEPOINT seed_error_catalog;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        return;
    }

    sqlite3_stmt* stmt = nullptr;
    const char* sql = "INSERT OR REPLACE INTO error_catalog (code, title, description, recovery) VALUES (?, ?, ?, ?);";
    int rc = sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr);
    if (rc == SQLITE_OK) {
        for (const auto& seed : seeds) {
            sqlite3_bind_text(stmt, 1, seed.code.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, seed.title.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 3, seed.desc.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 4, seed.rec.c_str(), -1, SQLITE_TRANSIENT);
            rc = sqlite3_step(stmt);
            sqlite3_reset(stmt);
            sqlite3_clear_bindings(stmt);
            if (rc != SQLITE_DONE) break;
            rc = SQLITE_OK;
        }
        sqlite3_finalize(stmt);
    }

    if (rc == SQLITE_OK) {
        sqlite3_exec(db, "RELEASE seed_error_catalog;", nullptr, nullptr, nullptr);
    } else {
        sqlite3_exec(db, "ROLLBACK TO seed_error_catalog; RELEASE seed_error_catalog;", nullptr, nullptr, nullptr);
    }
}

bool CacheManager::get_error_details(const std::string& code, std::string& title, std::string& desc, std::string& recovery) {
    {
        std::lock_guard<std::mutex> lk(db_mutex);
        if (db) {
            sqlite3_stmt* stmt = nullptr;
            const char* sql = "SELECT title, description, recovery FROM error_catalog WHERE code = ?;";
            if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(stmt, 1, code.c_str(), -1, SQLITE_STATIC);
                if (sqlite3_step(stmt) == SQLITE_ROW) {
                    const char* t = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
                    const char* d = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
                    const char* r = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2));
                    if (t) title = t;
                    if (d) desc = d;
                    if (r) recovery = r;
                    sqlite3_finalize(stmt);
                    return true;
                }
                sqlite3_finalize(stmt);
            }
        }
    }

    static const auto seeds = get_all_error_seeds();
    const auto it = std::find_if(seeds.begin(), seeds.end(),
                                 [&](const ErrorSeed& seed) { return seed.code == code; });
    if (it != seeds.end()) {
        title = it->title;
        desc = it->desc;
        recovery = it->rec;
        return true;
    }
    return false;
}
