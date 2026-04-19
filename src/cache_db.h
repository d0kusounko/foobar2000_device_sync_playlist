#pragma once
#include <string>
#include <vector>
#include <cstdint>

struct sqlite3;

namespace dsync {

    class WpdDevice;  // forward declaration

    struct CacheEntry {
        std::string source_path;
        int64_t source_mtime;
        int64_t source_size;
        std::string encoder_cmd;
        int rg_mode;
        std::string output_path;
    };

    class CacheDB {
    public:
        CacheDB();
        ~CacheDB();

        bool open(const char* output_dir, WpdDevice* wpd = nullptr);
        // Call after sync completes to write DB back to device (no-op for local paths)
        void sync_to_device(abort_callback& abort, WpdDevice* wpd = nullptr);
        // Interim flush: upload DB to device without permanently closing (WPD only)
        void flush_to_device(WpdDevice* wpd);
        void close();

        // Check if file needs re-encoding
        bool is_up_to_date(const char* source_path, int64_t source_mtime, int64_t source_size,
                           const char* encoder_cmd, int rg_mode, const char* output_path);

        // Update cache entry after successful encoding
        void update_entry(const char* source_path, int64_t source_mtime, int64_t source_size,
                          const char* encoder_cmd, int rg_mode, const char* output_path);

        // Get all cached output paths
        std::vector<std::string> get_all_output_paths();

        // Remove entries for paths no longer in any playlist
        void remove_entry(const char* output_path);

    private:
        sqlite3* m_db = nullptr;
        std::string m_local_path;   // local path of the SQLite file
        std::string m_remote_uri;   // canonical wpd: URI to write back to (empty = local only)
        std::string m_output_dir;   // original output_dir for WPD sync_to_device
        bool m_is_wpd = false;      // true if output is a WPD device path
        void create_tables();
    };

} // namespace dsync
