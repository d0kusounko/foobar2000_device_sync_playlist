#include "stdafx.h"
#include "cache_db.h"
#include "wpd_transfer.h"
#include "../vendor/sqlite/sqlite3.h"

namespace dsync {

    CacheDB::CacheDB() {}

    CacheDB::~CacheDB() {
        close();
    }

    // Returns true if the path is a local Windows path (drive letter or UNC).
    // wpd:\ and other URI schemes return false.
    static bool is_local_path(const char* path) {
        if (!path || !path[0]) return false;
        // Drive letter: "C:\"
        if (path[1] == ':') return true;
        // UNC: "\\"
        if (path[0] == '\\' && path[1] == '\\') return true;
        return false;
    }

    // Build a local temp path for the DB using profile dir + hash of output_dir.
    static std::string make_local_db_path(const char* output_dir) {
        pfc::string8 profile_native;
        filesystem::g_get_native_path(core_api::get_profile_path(), profile_native);

        uint64_t hash = 14695981039346656037ULL;
        for (const char* p = output_dir; *p; ++p) {
            hash ^= (unsigned char)*p;
            hash *= 1099511628211ULL;
        }
        char hash_str[32];
        sprintf_s(hash_str, "%016llx", (unsigned long long)hash);

        std::string db_path(profile_native.get_ptr());
        if (!db_path.empty() && db_path.back() != '\\') db_path += '\\';
        db_path += "dsync_cache_";
        db_path += hash_str;
        db_path += ".db";
        return db_path;
    }

    bool CacheDB::open(const char* output_dir, WpdDevice* wpd) {
        close();
        m_remote_uri.clear();
        m_local_path.clear();
        m_output_dir = output_dir ? output_dir : "";
        m_is_wpd = is_wpd_path(output_dir);

        abort_callback_impl abort;

        if (is_local_path(output_dir)) {
            // --- Local path: store DB alongside the output files ---
            std::string db_path = output_dir;
            if (!db_path.empty() && db_path.back() != '\\' && db_path.back() != '/')
                db_path += '\\';
            db_path += ".sync_cache.db";
            m_local_path = db_path;
        } else if (m_is_wpd && wpd) {
            // --- WPD device: use WPD API to download/upload cache DB ---
            m_local_path = make_local_db_path(output_dir);

            // If a local cache already exists, keep it: it may contain per-track updates
            // from a previously aborted sync and is always at least as up-to-date as the
            // device copy (we upload it after every successful sync).
            std::wstring local_w = utf8_to_wide(m_local_path);
            bool local_exists = (GetFileAttributesW(local_w.c_str()) != INVALID_FILE_ATTRIBUTES);

            if (!local_exists) {
                WpdPath parsed;
                if (parse_wpd_path(output_dir, parsed)) {
                    std::wstring folder_id = wpd->navigate(parsed.components, false);
                    if (!folder_id.empty()) {
                        std::wstring db_id = wpd->find_child(folder_id, L".sync_cache.db");
                        if (!db_id.empty()) {
                            if (wpd->copy_file_from(db_id, local_w)) {
                                console::printf("dsync: Downloaded cache DB from device via WPD");
                            } else {
                                console::printf("dsync: Failed to download cache DB from device");
                            }
                        } else {
                            console::printf("dsync: No existing cache DB on device, starting fresh");
                        }
                    } else {
                        console::printf("dsync: No existing cache DB on device, starting fresh");
                    }
                }
            } else {
                console::printf("dsync: Using existing local cache DB (resume support)");
            }
        } else {
            // --- Remote non-WPD (fallback) ---
            m_local_path = make_local_db_path(output_dir);
            console::printf("dsync: No existing cache DB on device, starting fresh");
        }

        // Open (or create) the local SQLite DB
        int wlen = MultiByteToWideChar(CP_UTF8, 0, m_local_path.c_str(), -1, nullptr, 0);
        std::wstring wdb(wlen, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, m_local_path.c_str(), -1, &wdb[0], wlen);

        int rc = sqlite3_open16(wdb.c_str(), &m_db);
        if (rc != SQLITE_OK) {
            if (m_db) { sqlite3_close(m_db); m_db = nullptr; }
            return false;
        }
        console::printf("dsync: Cache DB (local): %s", m_local_path.c_str());
        create_tables();
        return true;
    }

    void CacheDB::flush_to_device(WpdDevice* wpd) {
        if (!m_is_wpd || !wpd || m_local_path.empty() || !m_db) return;

        // Flush WAL and close so the file is fully written before upload
        sqlite3_exec(m_db, "PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr);
        sqlite3_close(m_db);
        m_db = nullptr;

        WpdPath parsed;
        if (parse_wpd_path(m_output_dir.c_str(), parsed)) {
            std::wstring folder_id = wpd->navigate(parsed.components, true);
            if (!folder_id.empty()) {
                std::wstring local_w = utf8_to_wide(m_local_path);
                if (wpd->copy_file_to(folder_id, local_w, L".sync_cache.db"))
                    console::printf("dsync: Interim cache DB flushed to device");
                else
                    console::printf("dsync: Warning: interim cache DB flush to device failed");
            }
        }

        // Reopen for continued use
        int wlen = MultiByteToWideChar(CP_UTF8, 0, m_local_path.c_str(), -1, nullptr, 0);
        std::wstring wdb(wlen, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, m_local_path.c_str(), -1, &wdb[0], wlen);
        if (sqlite3_open16(wdb.c_str(), &m_db) != SQLITE_OK) {
            if (m_db) { sqlite3_close(m_db); m_db = nullptr; }
            console::printf("dsync: Warning: failed to reopen cache DB after interim flush");
        }
    }

    void CacheDB::sync_to_device(abort_callback& abort, WpdDevice* wpd) {
        if (m_local_path.empty()) return;
        if (!m_is_wpd && m_remote_uri.empty()) return;  // local path, nothing to sync

        // Close SQLite before reading the file so all pages are flushed
        if (m_db) {
            sqlite3_exec(m_db, "PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr);
            sqlite3_close(m_db);
            m_db = nullptr;
        }

        if (m_is_wpd && wpd) {
            // Upload via WPD API
            WpdPath parsed;
            if (parse_wpd_path(m_output_dir.c_str(), parsed)) {
                std::wstring folder_id = wpd->navigate(parsed.components, true);
                if (!folder_id.empty()) {
                    std::wstring local_w = utf8_to_wide(m_local_path);
                    if (wpd->copy_file_to(folder_id, local_w, L".sync_cache.db")) {
                        console::printf("dsync: Uploaded cache DB to device via WPD");
                    } else {
                        console::printf("dsync: Warning: failed to upload cache DB to device via WPD");
                    }
                }
            }
            return;
        }

        // Fallback for non-WPD remote paths (unlikely to work for wpd: but kept as fallback)
        if (!m_remote_uri.empty()) {
            console::printf("dsync: Warning: non-WPD remote sync not supported, cache DB not uploaded");
        }
    }

    void CacheDB::close() {
        if (m_db) {
            sqlite3_close(m_db);
            m_db = nullptr;
        }
    }

    void CacheDB::create_tables() {
        if (!m_db) return;
        const char* sql =
            "CREATE TABLE IF NOT EXISTS file_cache ("
            "  source_path TEXT NOT NULL,"
            "  source_mtime INTEGER NOT NULL,"
            "  source_size INTEGER NOT NULL,"
            "  encoder_cmd TEXT NOT NULL,"
            "  rg_mode INTEGER NOT NULL,"
            "  output_path TEXT NOT NULL PRIMARY KEY"
            ");"
            "CREATE INDEX IF NOT EXISTS idx_source ON file_cache(source_path);";
        sqlite3_exec(m_db, sql, nullptr, nullptr, nullptr);
    }

    bool CacheDB::is_up_to_date(const char* source_path, int64_t source_mtime, int64_t source_size,
                                 const char* encoder_cmd, int rg_mode, const char* output_path) {
        if (!m_db) return false;

        const char* sql =
            "SELECT source_mtime, source_size, encoder_cmd, rg_mode FROM file_cache WHERE output_path = ?";
        sqlite3_stmt* stmt = nullptr;
        int rc = sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr);
        if (rc != SQLITE_OK) return false;

        sqlite3_bind_text(stmt, 1, output_path, -1, SQLITE_STATIC);

        bool up_to_date = false;
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            int64_t cached_mtime = sqlite3_column_int64(stmt, 0);
            int64_t cached_size = sqlite3_column_int64(stmt, 1);
            const char* cached_cmd = (const char*)sqlite3_column_text(stmt, 2);
            int cached_rg = sqlite3_column_int(stmt, 3);

            up_to_date = (cached_mtime == source_mtime &&
                          cached_size == source_size &&
                          cached_rg == rg_mode &&
                          cached_cmd && strcmp(cached_cmd, encoder_cmd) == 0);
        }

        sqlite3_finalize(stmt);
        return up_to_date;
    }

    void CacheDB::update_entry(const char* source_path, int64_t source_mtime, int64_t source_size,
                                const char* encoder_cmd, int rg_mode, const char* output_path) {
        if (!m_db) return;

        const char* sql =
            "INSERT OR REPLACE INTO file_cache (source_path, source_mtime, source_size, encoder_cmd, rg_mode, output_path) "
            "VALUES (?, ?, ?, ?, ?, ?)";
        sqlite3_stmt* stmt = nullptr;
        int rc = sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr);
        if (rc != SQLITE_OK) return;

        sqlite3_bind_text(stmt, 1, source_path, -1, SQLITE_STATIC);
        sqlite3_bind_int64(stmt, 2, source_mtime);
        sqlite3_bind_int64(stmt, 3, source_size);
        sqlite3_bind_text(stmt, 4, encoder_cmd, -1, SQLITE_STATIC);
        sqlite3_bind_int(stmt, 5, rg_mode);
        sqlite3_bind_text(stmt, 6, output_path, -1, SQLITE_STATIC);

        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    std::vector<std::string> CacheDB::get_all_output_paths() {
        std::vector<std::string> result;
        if (!m_db) return result;

        const char* sql = "SELECT output_path FROM file_cache";
        sqlite3_stmt* stmt = nullptr;
        int rc = sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr);
        if (rc != SQLITE_OK) return result;

        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const char* path = (const char*)sqlite3_column_text(stmt, 0);
            if (path) result.push_back(path);
        }

        sqlite3_finalize(stmt);
        return result;
    }

    void CacheDB::remove_entry(const char* output_path) {
        if (!m_db) return;

        const char* sql = "DELETE FROM file_cache WHERE output_path = ?";
        sqlite3_stmt* stmt = nullptr;
        int rc = sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr);
        if (rc != SQLITE_OK) return;

        sqlite3_bind_text(stmt, 1, output_path, -1, SQLITE_STATIC);
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

} // namespace dsync
