#pragma once
#include "stdafx.h"
#include "config.h"
#include "cache_db.h"

namespace dsync {

    // Case-insensitive path comparison for std::set/std::map (Windows paths)
    struct PathCiLess {
        bool operator()(const std::string& a, const std::string& b) const {
            return _stricmp(a.c_str(), b.c_str()) < 0;
        }
    };
    using path_set = std::set<std::string, PathCiLess>;

    class WpdDevice;  // forward declaration

    struct SyncResult {
        std::vector<pfc::string8> encoded_files;
        std::vector<pfc::string8> deleted_files;
        std::vector<pfc::string8> skipped_files;
        std::vector<pfc::string8> errors;
        double elapsed_seconds = 0.0;
    };

    class SyncEngine {
    public:
        // Public: track info collected on main thread
        struct TrackInfo {
            metadb_handle_ptr handle;
            pfc::string8 source_path;       // fb2k URI (file://...)
            pfc::string8 relative_path;     // Artist\Album\NN Title (UTF-8, for output filename)
            pfc::string8 playlist_name;
            file_info_impl cached_info;     // pre-read on main thread (for filename construction)
            bool has_info = false;
        };

        // Collect all tracks from selected playlists.
        // MUST be called from the main thread (uses playlist_manager).
        static std::vector<TrackInfo> collect_tracks(const SyncPreset& preset);

        // Run sync for a given preset.
        // tracks must be pre-collected on main thread via collect_tracks().
        // This function is safe to call from a worker thread.
        static SyncResult run_sync(const SyncPreset& preset,
                                   std::vector<TrackInfo>& tracks,
                                   threaded_process_status& status,
                                   abort_callback& abort);

        // Show result dialog on main thread
        static void show_result_dialog(const SyncResult& result, HWND parent);

    private:
        // Build output path for a track
        static pfc::string8 build_output_path(const SyncPreset& preset, const TrackInfo& track);

        // Full encode pipeline: decode -> encode -> write tags -> copy artwork.
        // p_copy_mutex: if non-null, acquired around directory creation and WPD copy ops
        //               so that multiple encoder threads don't race on filesystem.
        static bool encode_track(const TrackInfo& track, const SyncPreset& preset,
                                  const pfc::string8& output_path, threaded_process_status& status,
                                  abort_callback& abort, pfc::string8& error_msg,
                                  WpdDevice* wpd = nullptr,
                                  std::mutex* p_copy_mutex = nullptr,
                                  std::wstring* out_wpd_temp = nullptr);

        // Build encoder command with placeholders replaced
        static pfc::string8 build_encoder_command(const pfc::string8& cmd_template,
                                                    unsigned sample_rate, unsigned channels, unsigned bps,
                                                    const pfc::string8& input_path,
                                                    const pfc::string8& output_path);

        // Write raw PCM from foobar2000 decoder to temp file
        static bool decode_to_raw(const metadb_handle_ptr& handle, const SyncPreset& preset,
                                   const pfc::string8& raw_path, unsigned& out_sr, unsigned& out_ch,
                                   unsigned& out_bps, abort_callback& abort, pfc::string8& error_msg);

        // Read metadata from source file and write to encoded output file.
        // Reads directly from file (not metadb) for maximum reliability.
        // subsong: subsong index from handle->get_location().get_subsong()
        static bool write_tags(const pfc::string8& source_path_fb2k, t_uint32 subsong,
                               const SyncPreset& preset, const pfc::string8& output_path,
                               abort_callback& abort, pfc::string8& error_msg);

        // Copy embedded artwork from source to output file.
        // Non-fatal: returns true even if no artwork found or format unsupported.
        static bool copy_artwork(const pfc::string8& source_path_fb2k,
                                 const pfc::string8& output_path, abort_callback& abort);

        // Remove orphaned files and playlists from output directory.
        // valid_outputs: full paths of music files that should be kept.
        // valid_m3u_names: base filenames (e.g. "MyList.m3u8") that should be kept.
        static std::vector<pfc::string8> cleanup_orphans(const pfc::string8& output_dir,
                                                           const path_set& valid_outputs,
                                                           const path_set& valid_m3u_names,
                                                           CacheDB& cache,
                                                           WpdDevice* wpd = nullptr);

        // Create directory hierarchy
        static bool ensure_directory(const pfc::string8& path);

        // Write M3U8 playlist file
        static void write_playlist_file(const pfc::string8& output_dir, const pfc::string8& playlist_name,
                                         const std::vector<pfc::string8>& relative_paths,
                                         WpdDevice* wpd = nullptr);
    };

} // namespace dsync
