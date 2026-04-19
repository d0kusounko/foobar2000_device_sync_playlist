#include "stdafx.h"
#include "sync_engine.h"
#include "cache_db.h"
#include "wpd_transfer.h"
#include "resource.h"
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>

namespace dsync {

    // Helper: convert fb2k path (file://...) to native Windows path
    static std::string fb2k_path_to_native(const char* fb2k_path) {
        pfc::string8 native;
        if (pfc::string_find_first(fb2k_path, "file://") == 0) {
            filesystem::g_get_native_path(fb2k_path, native);
        } else {
            native = fb2k_path;
        }
        return std::string(native.get_ptr());
    }

    // Helper: sanitize one filename component (illegal chars → '_').
    // Input/output UTF-8. Multi-byte codepoints are copied as whole units.
    // Uses std::string internally to avoid pfc::string_base::add_char(t_uint32)
    // which sign-extends char bytes >= 0x80 to invalid Unicode codepoints.
    // Check if a name (case-insensitive, ignoring extension) is a Windows reserved device name.
    static bool is_reserved_device_name(const std::string& name) {
        // Extract base name (before first '.')
        std::string base = name;
        size_t dot = base.find('.');
        if (dot != std::string::npos) base = base.substr(0, dot);
        // Case-insensitive check
        if (base.size() == 3) {
            if (_stricmp(base.c_str(), "CON") == 0 ||
                _stricmp(base.c_str(), "PRN") == 0 ||
                _stricmp(base.c_str(), "AUX") == 0 ||
                _stricmp(base.c_str(), "NUL") == 0)
                return true;
        }
        if (base.size() == 4) {
            if ((_strnicmp(base.c_str(), "COM", 3) == 0 ||
                 _strnicmp(base.c_str(), "LPT", 3) == 0) &&
                base[3] >= '0' && base[3] <= '9')
                return true;
        }
        return false;
    }

    static pfc::string8 sanitize_filename(const char* name) {
        std::string result;
        const char* p = name;
        while (*p) {
            unsigned char c = (unsigned char)*p;
            if (c < 0x20) {
                // Control characters (0x00-0x1F) → skip
                ++p;
            } else if (c < 0x80) {
                // ASCII byte
                if (c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' ||
                    c == '"'  || c == '<' || c == '>' || c == '|') {
                    result += '_';
                } else {
                    result += (char)c;
                }
                ++p;
            } else {
                // Multi-byte UTF-8: determine sequence length and copy whole codepoint
                int seq = 1;
                if      ((c & 0xE0) == 0xC0) seq = 2;
                else if ((c & 0xF0) == 0xE0) seq = 3;
                else if ((c & 0xF8) == 0xF0) seq = 4;
                for (int i = 0; i < seq && *p; ++i, ++p)
                    result += *p;  // raw byte append — no sign-extension issue
            }
        }
        // Windows silently strips trailing dots and spaces from directory/file names,
        // causing path mismatch. Remove them explicitly.
        while (!result.empty() && (result.back() == '.' || result.back() == ' '))
            result.pop_back();
        if (result.empty()) result = "_";
        // Windows reserved device names (CON, PRN, AUX, NUL, COM0-9, LPT0-9)
        // cannot be used as file/directory names. Prefix with '_' to avoid conflicts.
        if (is_reserved_device_name(result))
            result = "_" + result;
        return pfc::string8(result.c_str());
    }

    // Helper: get file mtime + size
    static bool get_file_stats(const char* path, int64_t& mtime, int64_t& size) {
        struct _stat64 st;
        int len = MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
        std::wstring wpath(len, 0);
        MultiByteToWideChar(CP_UTF8, 0, path, -1, &wpath[0], len);
        if (_wstat64(wpath.c_str(), &st) == 0) { mtime = st.st_mtime; size = st.st_size; return true; }
        return false;
    }

    // Helper: build relative path string from file_info
    static pfc::string8 build_relative_path(const file_info& info) {
        // Prefer "albumartist", fall back to "album artist", then "Unknown Artist"
        const char* albumartist = info.meta_get("albumartist", 0);
        if (!albumartist || !*albumartist)
            albumartist = info.meta_get("album artist", 0);
        const char* album       = info.meta_get("album", 0);
        const char* title       = info.meta_get("title", 0);
        const char* tracknumber = info.meta_get("tracknumber", 0);

        // Use std::string to concatenate so that all raw UTF-8 bytes are preserved.
        std::string rel;
        rel += "music\\";
        rel += (albumartist && *albumartist)
            ? sanitize_filename(albumartist).get_ptr()
            : "Unknown Artist";
        rel += "\\";
        rel += (album && *album)
            ? sanitize_filename(album).get_ptr()
            : "Unknown Album";
        rel += "\\";
        if (tracknumber && *tracknumber) {
            int tn = atoi(tracknumber);
            if (tn > 0 && tn < 100) {
                char tn_buf[8];
                sprintf_s(tn_buf, "%02d", tn);
                rel += tn_buf;
            } else {
                rel += sanitize_filename(tracknumber).get_ptr();
            }
            rel += " ";
        }
        rel += (title && *title)
            ? sanitize_filename(title).get_ptr()
            : "Unknown Title";

        return pfc::string8(rel.c_str());
    }

    // -----------------------------------------------------------------------
    // collect_tracks  -- MUST run on main thread (uses playlist_manager)
    // -----------------------------------------------------------------------
    std::vector<SyncEngine::TrackInfo> SyncEngine::collect_tracks(const SyncPreset& preset) {
        std::vector<TrackInfo> tracks;
        auto plm = playlist_manager::get();
        t_size pl_count = plm->get_playlist_count();

        for (const auto& pl_name : preset.playlist_names) {
            bool found = false;
            for (t_size i = 0; i < pl_count && !found; i++) {
                pfc::string8 name;
                plm->playlist_get_name(i, name);
                if (strcmp(name.get_ptr(), pl_name.get_ptr()) != 0) continue;
                found = true;

                t_size item_count = plm->playlist_get_item_count(i);
                console::printf("dsync: Playlist \"%s\" has %u tracks", name.get_ptr(), (unsigned)item_count);

                for (t_size j = 0; j < item_count; j++) {
                    metadb_handle_ptr handle;
                    if (!plm->playlist_get_item_handle(handle, i, j)) continue;

                    TrackInfo ti;
                    ti.handle       = handle;
                    ti.source_path  = handle->get_location().get_path(); // fb2k URI
                    ti.playlist_name = name;

                    // Try metadb first (fast, main-thread safe)
                    if (handle->get_info(ti.cached_info) && ti.cached_info.meta_get_count() > 0) {
                        ti.has_info = true;
                    } else {
                        // Fallback: read from source file directly
                        // (handles cases where metadb hasn't indexed the file yet)
                        try {
                            abort_callback_impl dummy;
                            service_ptr_t<input_decoder> dec;
                            input_entry::g_open_for_decoding(dec, nullptr, ti.source_path.get_ptr(), dummy);
                            file_info_impl finfo;
                            dec->get_info(ti.handle->get_location().get_subsong(), finfo, dummy);
                            if (finfo.meta_get_count() > 0) {
                                ti.cached_info = finfo;
                                ti.has_info = true;
                                console::printf("dsync:   [%u] read info from file (metadb miss)", (unsigned)j);
                            }
                        } catch (...) {}
                    }

                    if (ti.has_info) {
                        ti.relative_path = build_relative_path(ti.cached_info);
                        console::printf("dsync:   [%u] \"%s\"", (unsigned)j, ti.relative_path.get_ptr());
                    } else {
                        // Last resort: use source filename as path
                        pfc::string8 fn;
                        filesystem::g_get_display_path(ti.source_path, fn);
                        ti.relative_path = fn;
                        console::printf("dsync:   [%u] no info, fallback: %s", (unsigned)j, fn.get_ptr());
                    }

                    tracks.push_back(std::move(ti));
                }
            }
        }
        console::printf("dsync: Collected %u tracks total", (unsigned)tracks.size());
        return tracks;
    }

    pfc::string8 SyncEngine::build_output_path(const SyncPreset& preset, const TrackInfo& track) {
        pfc::string8 path;
        path << preset.output_path;
        if (path.get_length() > 0) {
            char last = path[path.get_length() - 1];
            if (last != '\\' && last != '/') path << "\\";
        }
        path << track.relative_path;
        path << "." << preset.output_ext;
        return path;
    }

    // Check if a directory exists using g_list_directory.
    // Works for local and wpd:\ paths. Also warms up the WPD internal object cache.
    static bool fs_dir_exists(const std::string& path, abort_callback& abort) {
        struct DummyCb : directory_callback {
            bool on_entry(filesystem*, abort_callback&, const char*, bool,
                          const t_filestats&) override { return false; }
        } cb;
        try {
            filesystem::g_list_directory(path.c_str(), cb, abort);
            return true; // no exception = accessible
        } catch (...) {
            return false;
        }
    }

    // Recursively ensure a directory exists.
    // Calls fs_dir_exists (via g_list_directory) on each ancestor to warm up
    // the WPD object-ID cache before calling g_create_directory on new children.
    static bool ensure_dir_recursive(const std::string& path, abort_callback& abort) {
        if (fs_dir_exists(path, abort)) return true;

        size_t sep = path.find_last_of("\\/");
        if (sep == std::string::npos || sep == 0) return false;
        std::string parent = path.substr(0, sep);
        std::string name   = path.substr(sep + 1);
        if (name.empty()) return false;

        // Stop recursing when parent is at the scheme/drive root level.
        // e.g. parent = "wpd:\Pixel 5" or "C:" (colon present, no slash after it).
        {
            size_t colon = parent.find(':');
            if (colon != std::string::npos &&
                parent.find_first_of("\\/", colon + 1) == std::string::npos) {
                if (!fs_dir_exists(parent, abort)) {
                    console::printf("dsync: root not accessible: \"%s\"", parent.c_str());
                    return false;
                }
                goto create_it;
            }
        }

        if (!ensure_dir_recursive(parent, abort)) return false;

    create_it:
        try {
            filesystem::g_create_directory(path.c_str(), abort);
            console::printf("dsync: Created dir: \"%s\"", path.c_str());
            return true;
        } catch (...) {
            // May fail if another thread created the directory concurrently — re-check
            if (fs_dir_exists(path, abort)) return true;
            console::printf("dsync: g_create_directory(\"%s\") failed", path.c_str());
            return false;
        }
    }

    bool SyncEngine::ensure_directory(const pfc::string8& path) {
        std::string spath(path.get_ptr());
        size_t pos = spath.find_last_of("\\/");
        if (pos == std::string::npos) return true;
        std::string dir = spath.substr(0, pos);
        if (dir.empty()) return true;
        abort_callback_impl dummy;
        return ensure_dir_recursive(dir, dummy);
    }

    // Returns the directory containing foobar2000.exe (no trailing backslash), UTF-8.
    static std::string get_fb2k_dir() {
        wchar_t exe_path[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
        std::wstring wp(exe_path);
        size_t slash = wp.find_last_of(L"\\/");
        if (slash != std::wstring::npos) wp = wp.substr(0, slash);
        int n = WideCharToMultiByte(CP_UTF8, 0, wp.c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string utf8(n - 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, wp.c_str(), -1, &utf8[0], n, nullptr, nullptr);
        return utf8;
    }

    pfc::string8 SyncEngine::build_encoder_command(const pfc::string8& cmd_template,
                                                     unsigned sample_rate, unsigned channels, unsigned bps,
                                                     const pfc::string8& input_path,
                                                     const pfc::string8& output_path) {
        std::string s(cmd_template.get_ptr());
        auto replace_all = [](std::string& str, const std::string& from, const std::string& to) {
            size_t pos = 0;
            while ((pos = str.find(from, pos)) != std::string::npos) {
                str.replace(pos, from.length(), to);
                pos += to.length();
            }
        };
        // %fb2k% → foobar2000.exe のあるディレクトリ (末尾バックスラッシュなし)
        std::string fb2k_dir = get_fb2k_dir();
        console::printf("dsync: %%fb2k%% = \"%s\"", fb2k_dir.c_str());
        replace_all(s, "%fb2k%", fb2k_dir);
        pfc::string8 sr; sr << sample_rate;
        pfc::string8 ch; ch << channels;
        pfc::string8 bp; bp << bps;
        replace_all(s, "%sr%",  std::string(sr.get_ptr()));
        replace_all(s, "%ch%",  std::string(ch.get_ptr()));
        replace_all(s, "%bps%", std::string(bp.get_ptr()));
        replace_all(s, "%in%",  std::string("\"") + input_path.get_ptr()  + "\"");
        replace_all(s, "%out%", std::string("\"") + output_path.get_ptr() + "\"");
        return pfc::string8(s.c_str());
    }

    bool SyncEngine::decode_to_raw(const metadb_handle_ptr& handle, const SyncPreset& preset,
                                     const pfc::string8& raw_path, unsigned& out_sr, unsigned& out_ch,
                                     unsigned& out_bps, abort_callback& abort, pfc::string8& error_msg) {
        try {
            service_ptr_t<input_decoder> decoder;
            console::printf("dsync: Decoding: %s", handle->get_location().get_path());
            input_entry::g_open_for_decoding(decoder, nullptr, handle->get_location().get_path(), abort);
            decoder->initialize(handle->get_location().get_subsong(), input_flag_no_seeking, abort);

            FILE* fp = nullptr;
            {
                int len = MultiByteToWideChar(CP_UTF8, 0, raw_path.get_ptr(), -1, nullptr, 0);
                std::wstring wp(len, 0);
                MultiByteToWideChar(CP_UTF8, 0, raw_path.get_ptr(), -1, &wp[0], len);
                fp = _wfopen(wp.c_str(), L"wb");
            }
            if (!fp) { error_msg = "Failed to create temp raw file"; return false; }

            audio_chunk_impl chunk;
            bool first = true;
            unsigned sr = 0, ch = 0;

            audio_sample rg_scale = 1.0f;
            if (preset.rg_mode == RGMode::Apply) {
                file_info_impl info;
                if (handle->get_info(info)) {
                    t_replaygain_config rg_config;
                    rg_config.m_source_mode       = t_replaygain_config::source_mode_track;
                    rg_config.m_processing_mode   = t_replaygain_config::processing_mode_gain;
                    rg_config.m_preamp_with_rg    = 0;
                    rg_config.m_preamp_without_rg = 0;
                    rg_scale = rg_config.query_scale(info);
                }
            }

            t_size total_samples = 0;
            while (decoder->run(chunk, abort)) {
                if (first) {
                    sr = chunk.get_sample_rate();
                    ch = chunk.get_channel_count();
                    first = false;
                    console::printf("dsync: Audio: sr=%u ch=%u", sr, ch);
                }
                if (preset.rg_mode == RGMode::Apply && rg_scale != 1.0f) {
                    audio_sample* data = chunk.get_data();
                    t_size n = chunk.get_sample_count() * chunk.get_channel_count();
                    for (t_size s = 0; s < n; s++) {
                        data[s] *= rg_scale;
                        if (data[s] >  1.0f) data[s] =  1.0f;
                        if (data[s] < -1.0f) data[s] = -1.0f;
                    }
                }
                t_size sc = chunk.get_sample_count(), cc = chunk.get_channel_count();
                const audio_sample* src = chunk.get_data();
                std::vector<int16_t> pcm(sc * cc);
                for (t_size i = 0; i < sc * cc; i++) {
                    float v = src[i];
                    if (v >  1.0f) v =  1.0f;
                    if (v < -1.0f) v = -1.0f;
                    pcm[i] = (int16_t)(v * 32767.0f);
                }
                fwrite(pcm.data(), sizeof(int16_t), pcm.size(), fp);
                total_samples += sc;
            }
            fclose(fp);
            console::printf("dsync: Decoded %u samples", (unsigned)total_samples);
            out_sr = sr; out_ch = ch; out_bps = 16;
            return (sr > 0);
        } catch (const exception_aborted&) {
            throw;
        } catch (const std::exception& e) {
            error_msg = e.what();
            console::printf("dsync: Decode error: %s", e.what());
            return false;
        }
    }

    // -----------------------------------------------------------------------
    // write_tags -- reads metadata from source FILE (not metadb) and writes
    //               it to the encoded output file.
    //               Reading from file directly is the most reliable approach
    //               and works for any character encoding.
    // -----------------------------------------------------------------------
    bool SyncEngine::write_tags(const pfc::string8& source_path_fb2k, t_uint32 subsong,
                                const SyncPreset& preset, const pfc::string8& output_path,
                                abort_callback& abort, pfc::string8& error_msg) {
        try {
            // Step 1: Read metadata from source file directly (not metadb)
            service_ptr_t<input_decoder> dec;
            input_entry::g_open_for_decoding(dec, nullptr, source_path_fb2k.get_ptr(), abort);
            file_info_impl src_info;
            dec->get_info(subsong, src_info, abort);

            t_size field_count = src_info.meta_get_count();
            console::printf("dsync: Tag source has %u metadata fields", (unsigned)field_count);

            // Log all fields for debugging
            for (t_size i = 0; i < field_count; i++) {
                console::printf("dsync:   %s = %s",
                    src_info.meta_enum_name(i),
                    src_info.meta_enum_value(i, 0));
            }

            // Step 2: Convert output path to canonical foobar2000 URI
            pfc::string8 output_uri;
            filesystem::g_get_canonical_path(output_path.get_ptr(), output_uri);
            console::printf("dsync: Writing tags to: %s", output_uri.get_ptr());

            // Step 3: Open output file for tag writing
            service_ptr_t<input_info_writer> writer;
            input_entry::g_open_for_info_write(writer, nullptr, output_uri.get_ptr(), abort);

            // Step 4: Prepare info (copy all metadata, handle ReplayGain mode)
            file_info_impl write_info(src_info);
            if (preset.rg_mode == RGMode::Strip || preset.rg_mode == RGMode::Apply) {
                write_info.set_replaygain(replaygain_info_invalid);
            }

            writer->set_info(0, write_info, abort);
            writer->commit(abort);
            console::printf("dsync: Tags written: %u fields", (unsigned)field_count);
            return true;

        } catch (const exception_aborted&) {
            throw;
        } catch (const std::exception& e) {
            error_msg = "Failed to write tags: ";
            error_msg << e.what();
            console::printf("dsync: %s", error_msg.get_ptr());
            return false;
        } catch (...) {
            error_msg = "Failed to write tags (unknown error)";
            console::print("dsync: Failed to write tags (unknown error)");
            return false;
        }
    }

    // -----------------------------------------------------------------------
    // copy_artwork -- copies all embedded artwork from source to output.
    //                Non-fatal: returns true even if no artwork or unsupported format.
    // -----------------------------------------------------------------------
    bool SyncEngine::copy_artwork(const pfc::string8& source_path_fb2k,
                                   const pfc::string8& output_path, abort_callback& abort) {
        // Artwork types to copy in priority order
        static const GUID* const art_ids[] = {
            &album_art_ids::cover_front,
            &album_art_ids::cover_back,
            &album_art_ids::disc,
            &album_art_ids::artist,
        };
        static const char* const art_names[] = {
            "cover_front", "cover_back", "disc", "artist"
        };
        static const int art_count = 4;

        try {
            // Find extractor for source format
            service_ptr_t<album_art_extractor> extractor;
            if (!album_art_extractor::g_get_interface(extractor, source_path_fb2k.get_ptr())) {
                console::print("dsync: No artwork extractor for source format");
                return true;
            }

            auto inst = extractor->open(nullptr, source_path_fb2k.get_ptr(), abort);

            // Collect artwork
            std::vector<std::pair<const GUID*, album_art_data_ptr>> found;
            for (int i = 0; i < art_count; i++) {
                try {
                    auto data = inst->query(*art_ids[i], abort);
                    if (data.is_valid()) {
                        found.push_back({ art_ids[i], data });
                        console::printf("dsync: Found artwork: %s (%u bytes)",
                            art_names[i], (unsigned)data->get_size());
                    }
                } catch (...) {} // artwork type not found
            }

            if (found.empty()) {
                console::print("dsync: No embedded artwork in source");
                return true;
            }

            // Find editor for output format
            pfc::string8 output_uri;
            filesystem::g_get_canonical_path(output_path.get_ptr(), output_uri);

            service_ptr_t<album_art_editor> editor;
            if (!album_art_editor::g_get_interface(editor, output_uri.get_ptr())) {
                console::print("dsync: Output format does not support embedded artwork");
                return true;
            }

            auto edit_inst = editor->open(nullptr, output_uri.get_ptr(), abort);
            for (auto& [guid, data] : found) {
                edit_inst->set(*guid, data, abort);
            }
            edit_inst->commit(abort);
            console::printf("dsync: Artwork copied: %u image(s)", (unsigned)found.size());
            return true;

        } catch (const exception_aborted&) {
            throw;
        } catch (const std::exception& e) {
            console::printf("dsync: Artwork copy warning: %s", e.what());
            return true; // non-fatal
        } catch (...) {
            console::print("dsync: Artwork copy warning (unknown error)");
            return true;
        }
    }

    bool SyncEngine::encode_track(const TrackInfo& track, const SyncPreset& preset,
                                    const pfc::string8& output_path, threaded_process_status& status,
                                    abort_callback& abort, pfc::string8& error_msg,
                                    WpdDevice* wpd, std::mutex* p_copy_mutex,
                                    std::wstring* out_wpd_temp) {
        // --- Temp file paths (unique per thread via pid+tid+seq) ---
        wchar_t temp_dir_w[MAX_PATH];
        GetTempPathW(MAX_PATH, temp_dir_w);
        DWORD pid  = GetCurrentProcessId();
        DWORD tid_val = GetCurrentThreadId();
        static std::atomic<unsigned> s_seq{0};
        unsigned seq = s_seq.fetch_add(1);
        std::wstring uid = std::to_wstring(pid) + L"_" + std::to_wstring(tid_val)
                         + L"_" + std::to_wstring(seq);

        // Raw PCM temp file
        std::wstring raw_path_w = std::wstring(temp_dir_w) + L"fb2k_sync_" + uid + L".raw";
        int raw_utf8_len = WideCharToMultiByte(CP_UTF8, 0, raw_path_w.c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string raw_path_utf8(raw_utf8_len - 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, raw_path_w.c_str(), -1, &raw_path_utf8[0], raw_utf8_len, nullptr, nullptr);
        pfc::string8 raw_path(raw_path_utf8.c_str());

        // Encoded output temp file
        int ext_wlen = MultiByteToWideChar(CP_UTF8, 0, preset.output_ext.get_ptr(), -1, nullptr, 0);
        std::wstring ext_w(ext_wlen, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, preset.output_ext.get_ptr(), -1, &ext_w[0], ext_wlen);
        ext_w.resize(ext_w.size() - 1);
        std::wstring enc_temp_path_w = std::wstring(temp_dir_w) + L"fb2k_enc_" + uid + L"." + ext_w;
        int enc_utf8_len = WideCharToMultiByte(CP_UTF8, 0, enc_temp_path_w.c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string enc_temp_path_utf8(enc_utf8_len - 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, enc_temp_path_w.c_str(), -1, &enc_temp_path_utf8[0], enc_utf8_len, nullptr, nullptr);
        pfc::string8 enc_temp_path(enc_temp_path_utf8.c_str());

        // --- Ensure output directory ---
        if (!wpd) {
            if (p_copy_mutex) {
                std::lock_guard<std::mutex> lk(*p_copy_mutex);
                if (!ensure_directory(output_path)) {
                    error_msg = "Failed to create output directory";
                    return false;
                }
            } else if (!ensure_directory(output_path)) {
                error_msg = "Failed to create output directory";
                return false;
            }
        }

        // --- Decode to raw PCM temp file ---
        unsigned sr = 0, ch = 0, bps = 0;
        if (!decode_to_raw(track.handle, preset, raw_path, sr, ch, bps, abort, error_msg)) {
            DeleteFileW(raw_path_w.c_str());
            return false;
        }

        // --- Encode ---
        pfc::string8 cmd = build_encoder_command(preset.encoder_cmd, sr, ch, bps,
                                                 pfc::string8(raw_path), enc_temp_path);
        console::printf("dsync: Encoder command: %s", cmd.get_ptr());

        int wcmd_len = MultiByteToWideChar(CP_UTF8, 0, cmd.get_ptr(), -1, nullptr, 0);
        std::wstring wcmd(wcmd_len, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, cmd.get_ptr(), -1, &wcmd[0], wcmd_len);
        std::vector<wchar_t> wcmd_buf(wcmd.begin(), wcmd.end());
        wcmd_buf.push_back(L'\0');

        STARTUPINFOW si = {};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi = {};

        if (!CreateProcessW(nullptr, wcmd_buf.data(), nullptr, nullptr, FALSE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            DWORD err = GetLastError();
            error_msg = "Failed to start encoder (error ";
            error_msg << (int)err << "): " << cmd.get_ptr();
            console::printf("dsync: %s", error_msg.get_ptr());
            DeleteFileW(raw_path_w.c_str());
            return false;
        }
        console::printf("dsync: Encoder PID %u", (unsigned)pi.dwProcessId);

        while (true) {
            if (WaitForSingleObject(pi.hProcess, 200) == WAIT_OBJECT_0) break;
            if (abort.is_aborting()) {
                TerminateProcess(pi.hProcess, 1);
                CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
                DeleteFileW(raw_path_w.c_str());
                throw exception_aborted();
            }
        }
        DWORD exit_code = 0;
        GetExitCodeProcess(pi.hProcess, &exit_code);
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
        DeleteFileW(raw_path_w.c_str());

        if (exit_code != 0) {
            error_msg = "Encoder exited with code ";
            error_msg << (int)exit_code;
            console::printf("dsync: %s", error_msg.get_ptr());
            DeleteFileW(enc_temp_path_w.c_str());
            return false;
        }

        // --- WPD device: write tags/artwork to local temp, then copy to device ---
        if (wpd) {
            {
                pfc::string8 tag_error;
                if (!write_tags(track.source_path, track.handle->get_location().get_subsong(),
                                preset, enc_temp_path, abort, tag_error)) {
                    console::printf("dsync: Tag write failed (wpd): %s", tag_error.get_ptr());
                }
            }
            copy_artwork(track.source_path, enc_temp_path, abort);

            // Deferred WPD transfer: return temp path to caller, skip device copy here
            if (out_wpd_temp) {
                *out_wpd_temp = enc_temp_path_w;
                return true;
            }

            std::string out_str(output_path.get_ptr());
            size_t last_sep = out_str.find_last_of("\\/");
            if (last_sep == std::string::npos) {
                error_msg = "Invalid output path format";
                DeleteFileW(enc_temp_path_w.c_str());
                return false;
            }
            std::string filename_str = out_str.substr(last_sep + 1);
            std::string folder_str = out_str.substr(0, last_sep);

            WpdPath folder_parsed;
            if (!parse_wpd_path(folder_str.c_str(), folder_parsed)) {
                error_msg = "Invalid wpd: folder path";
                DeleteFileW(enc_temp_path_w.c_str());
                return false;
            }

            bool wpd_ok = false;
            {
                std::unique_lock<std::mutex> lk;
                if (p_copy_mutex) lk = std::unique_lock<std::mutex>(*p_copy_mutex);

                std::wstring folder_id = wpd->navigate(folder_parsed.components, true);
                if (folder_id.empty()) {
                    error_msg = "Failed to create directory on device";
                } else if (!wpd->copy_file_to(folder_id, enc_temp_path_w, utf8_to_wide(filename_str))) {
                    error_msg = "Failed to copy file to device";
                } else {
                    wpd_ok = true;
                }
            }

            DeleteFileW(enc_temp_path_w.c_str());
            if (!wpd_ok) return false;
            console::printf("dsync: Encoded (wpd): %s", output_path.get_ptr());
            return true;
        }

        // --- Local path: move encoded temp to final destination using Win32 API ---
        {
            // Build wide output path
            int out_wlen = MultiByteToWideChar(CP_UTF8, 0, output_path.get_ptr(), -1, nullptr, 0);
            std::wstring out_w(out_wlen, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, output_path.get_ptr(), -1, &out_w[0], out_wlen);
            out_w.resize(out_w.size() - 1);

            // Remove destination if exists, then move temp → final
            DeleteFileW(out_w.c_str());
            if (!MoveFileW(enc_temp_path_w.c_str(), out_w.c_str())) {
                // MoveFile fails across volumes; fall back to CopyFile + Delete
                if (!CopyFileW(enc_temp_path_w.c_str(), out_w.c_str(), FALSE)) {
                    DWORD err = GetLastError();
                    error_msg = "Failed to copy encoded file to output (error ";
                    error_msg << (int)err << ")";
                    console::printf("dsync: %s — src=%s dst=%s",
                                    error_msg.get_ptr(), enc_temp_path_utf8.c_str(), output_path.get_ptr());
                    DeleteFileW(enc_temp_path_w.c_str());
                    return false;
                }
                DeleteFileW(enc_temp_path_w.c_str());
            }
        }
        console::printf("dsync: Encoded: %s", output_path.get_ptr());

        // --- Write tags ---
        pfc::string8 tag_error;
        if (!write_tags(track.source_path, track.handle->get_location().get_subsong(),
                        preset, output_path, abort, tag_error)) {
            error_msg = tag_error;
            console::printf("dsync: Tag write failed: %s", tag_error.get_ptr());
        }

        // --- Copy artwork ---
        copy_artwork(track.source_path, output_path, abort);

        return true;
    }

    // Recursive directory scan using foobar2000 filesystem API.
    // Works for both local paths and wpd:\ paths.
    // Calls callback(url, is_dir) for each entry.
    static void scan_directory_recursive(const char* dir_uri,
                                          abort_callback& abort,
                                          const std::function<void(const char*, bool)>& cb) {
        struct mycb : directory_callback {
            const std::function<void(const char*, bool)>& fn;
            abort_callback& abort;
            mycb(const std::function<void(const char*, bool)>& f, abort_callback& a) : fn(f), abort(a) {}
            bool on_entry(filesystem* owner, abort_callback& ab, const char* url,
                          bool is_subdir, const t_filestats&) override {
                fn(url, is_subdir);
                if (is_subdir) {
                    try {
                        scan_directory_recursive(url, abort,
                            // Can't capture lambda recursively; use owner->list_directory
                            // instead — but we need a trampoline. Use a flat callback.
                            fn);
                    } catch (...) {}
                }
                return true;
            }
        } cb_impl(cb, abort);
        try {
            filesystem::g_list_directory(dir_uri, cb_impl, abort);
        } catch (...) {}
    }

    std::vector<pfc::string8> SyncEngine::cleanup_orphans(const pfc::string8& output_dir,
                                                             const path_set& valid_outputs,
                                                             const path_set& valid_m3u_names,
                                                             CacheDB& cache,
                                                             WpdDevice* wpd) {
        std::vector<pfc::string8> deleted;
        abort_callback_impl abort;

        // --- WPD device cleanup ---
        if (wpd) {
            // Cache-based deletion first
            for (const auto& cp : cache.get_all_output_paths()) {
                if (valid_outputs.find(cp) == valid_outputs.end()) {
                    // Parse path and delete via WPD
                    std::string cp_str(cp);
                    size_t last_sep = cp_str.find_last_of("\\/");
                    if (last_sep != std::string::npos) {
                        std::string folder_str = cp_str.substr(0, last_sep);
                        std::string fname = cp_str.substr(last_sep + 1);
                        WpdPath fp;
                        if (parse_wpd_path(folder_str.c_str(), fp)) {
                            std::wstring fid = wpd->navigate(fp.components, false);
                            if (!fid.empty()) {
                                std::wstring obj = wpd->find_child(fid, utf8_to_wide(fname));
                                if (!obj.empty()) {
                                    wpd->delete_object(obj);
                                    deleted.push_back(pfc::string8(cp.c_str()));
                                    console::printf("dsync: Deleted orphan (wpd): %s", cp.c_str());
                                }
                            }
                        }
                    }
                    cache.remove_entry(cp.c_str());
                }
            }

            // Filesystem scan via WPD
            WpdPath base_parsed;
            if (parse_wpd_path(output_dir.get_ptr(), base_parsed)) {
                std::wstring base_id = wpd->navigate(base_parsed.components, false);
                if (!base_id.empty()) {
                    std::string base_str(output_dir.get_ptr());
                    if (!base_str.empty() && base_str.back() != '\\') base_str += '\\';

                    struct WpdEntry {
                        std::wstring object_id;
                        std::string full_path;
                        bool is_folder;
                    };
                    std::vector<WpdEntry> entries;

                    wpd->scan_recursive(base_id, L"",
                        [&](const std::wstring& oid, const std::string& rel, bool is_dir) {
                            WpdEntry e;
                            e.object_id = oid;
                            e.full_path = base_str + rel;
                            e.is_folder = is_dir;
                            entries.push_back(std::move(e));
                        });

                    // Delete orphan files
                    for (auto& e : entries) {
                        if (e.is_folder) continue;
                        size_t dot = e.full_path.find_last_of('.');
                        std::string ext = (dot != std::string::npos) ? e.full_path.substr(dot) : "";
                        for (auto& c : ext) c = (char)tolower((unsigned char)c);
                        if (ext == ".db") continue;

                        if (ext == ".m3u8" || ext == ".m3u") {
                            size_t sl = e.full_path.find_last_of("\\/");
                            std::string fname = (sl != std::string::npos) ? e.full_path.substr(sl + 1) : e.full_path;
                            if (valid_m3u_names.find(fname) == valid_m3u_names.end()) {
                                if (wpd->delete_object(e.object_id)) {
                                    deleted.push_back(pfc::string8(e.full_path.c_str()));
                                    console::printf("dsync: Deleted orphan playlist (wpd): %s", e.full_path.c_str());
                                }
                            }
                        } else {
                            if (valid_outputs.find(e.full_path) == valid_outputs.end()) {
                                if (wpd->delete_object(e.object_id)) {
                                    deleted.push_back(pfc::string8(e.full_path.c_str()));
                                    console::printf("dsync: Deleted orphan (wpd): %s", e.full_path.c_str());
                                }
                                cache.remove_entry(e.full_path.c_str());
                            }
                        }
                    }

                    // Delete empty folders (deepest first)
                    std::vector<WpdEntry> folders;
                    for (auto& e : entries) if (e.is_folder) folders.push_back(e);
                    std::sort(folders.begin(), folders.end(),
                        [](const WpdEntry& a, const WpdEntry& b) {
                            return a.full_path.size() > b.full_path.size();
                        });
                    for (auto& f : folders) {
                        auto children = wpd->list_children(f.object_id);
                        if (children.empty()) {
                            wpd->delete_object(f.object_id);
                            console::printf("dsync: Removed empty dir (wpd): %s", f.full_path.c_str());
                        }
                    }
                }
            }
            return deleted;
        }

        // --- Local path cleanup ---
        // Get canonical URI for the output directory
        pfc::string8 dir_uri;
        try {
            filesystem::g_get_canonical_path(output_dir.get_ptr(), dir_uri);
        } catch (...) {
            dir_uri = output_dir;
        }

        // --- Pass 1: cache-based deletion of orphaned music files ---
        for (const auto& cp : cache.get_all_output_paths()) {
            if (valid_outputs.find(cp) == valid_outputs.end()) {
                try {
                    pfc::string8 cp_uri;
                    filesystem::g_get_canonical_path(cp.c_str(), cp_uri);
                    filesystem::g_remove(cp_uri.get_ptr(), abort);
                    deleted.push_back(pfc::string8(cp.c_str()));
                    console::printf("dsync: Deleted orphan: %s", cp.c_str());
                } catch (...) {}
                cache.remove_entry(cp.c_str());
            }
        }

        // --- Pass 2: filesystem scan (works for wpd:\ too) ---
        // Collect dirs and files separately so we can do dir cleanup after
        std::vector<std::string> found_dirs;

        scan_directory_recursive(dir_uri.get_ptr(), abort,
            [&](const char* url, bool is_dir) {
                if (is_dir) {
                    found_dirs.push_back(url);
                    return;
                }

                // Determine extension from URL
                std::string surl(url);
                size_t dot = surl.find_last_of('.');
                std::string ext = (dot != std::string::npos) ? surl.substr(dot) : "";
                // lowercase ext
                for (auto& c : ext) c = (char)tolower((unsigned char)c);

                if (ext == ".db") return; // always keep cache DB

                if (ext == ".m3u8" || ext == ".m3u") {
                    // Get filename part
                    size_t sl = surl.find_last_of("/\\");
                    std::string fname = (sl != std::string::npos) ? surl.substr(sl + 1) : surl;
                    if (valid_m3u_names.find(fname) == valid_m3u_names.end()) {
                        try {
                            filesystem::g_remove(url, abort);
                            deleted.push_back(pfc::string8(url));
                            console::printf("dsync: Deleted orphan playlist: %s", url);
                        } catch (...) {}
                    }
                } else {
                    // Music / other file: compare against valid_outputs
                    // valid_outputs stores native-style paths; convert URL to native for comparison
                    pfc::string8 native;
                    try { filesystem::g_get_native_path(url, native); } catch (...) { native = url; }
                    std::string native_str(native.get_ptr());
                    if (valid_outputs.find(native_str) == valid_outputs.end() &&
                        valid_outputs.find(surl) == valid_outputs.end()) {
                        try {
                            filesystem::g_remove(url, abort);
                            deleted.push_back(pfc::string8(url));
                            console::printf("dsync: Deleted orphan file: %s", url);
                        } catch (...) {}
                        cache.remove_entry(native_str.c_str());
                        cache.remove_entry(surl.c_str());
                    }
                }
            });

        // --- Pass 3: remove empty subdirectories (deepest first) ---
        // found_dirs is in traversal order (parent before child), so reverse for bottom-up
        std::reverse(found_dirs.begin(), found_dirs.end());
        for (const auto& d : found_dirs) {
            try {
                if (filesystem::g_is_empty_directory(d.c_str(), abort)) {
                    filesystem::g_remove(d.c_str(), abort);
                    console::printf("dsync: Removed empty dir: %s", d.c_str());
                }
            } catch (...) {}
        }

        return deleted;
    }

    void SyncEngine::write_playlist_file(const pfc::string8& output_dir, const pfc::string8& playlist_name,
                                           const std::vector<pfc::string8>& relative_paths,
                                           WpdDevice* wpd) {
        std::string m3u_name = std::string(sanitize_filename(playlist_name.get_ptr()).get_ptr()) + ".m3u8";

        // Build content in memory
        std::string content;
        content += "\xEF\xBB\xBF"; // UTF-8 BOM
        content += "#EXTM3U\r\n";
        for (const auto& rel : relative_paths) {
            content += rel.get_ptr();
            content += "\r\n";
        }

        if (wpd) {
            // Write to local temp, then copy to device via WPD
            wchar_t temp_dir[MAX_PATH];
            GetTempPathW(MAX_PATH, temp_dir);
            std::wstring temp_w = std::wstring(temp_dir) + L"dsync_m3u_"
                + std::to_wstring(GetCurrentProcessId()) + L".m3u8";

            HANDLE hFile = CreateFileW(temp_w.c_str(), GENERIC_WRITE, 0, nullptr,
                                        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hFile == INVALID_HANDLE_VALUE) {
                console::printf("dsync: Failed to create temp playlist file");
                return;
            }
            DWORD written;
            WriteFile(hFile, content.data(), (DWORD)content.size(), &written, nullptr);
            CloseHandle(hFile);

            WpdPath wpd_parsed;
            if (parse_wpd_path(output_dir.get_ptr(), wpd_parsed)) {
                std::wstring folder_id = wpd->navigate(wpd_parsed.components, true);
                if (!folder_id.empty()) {
                    wpd->copy_file_to(folder_id, temp_w, utf8_to_wide(m3u_name));
                    console::printf("dsync: Wrote playlist (wpd): %s (%u entries)",
                        m3u_name.c_str(), (unsigned)relative_paths.size());
                }
            }
            DeleteFileW(temp_w.c_str());
            return;
        }

        // --- Local path ---
        try {
            pfc::string8 m3u_path;
            m3u_path << output_dir;
            if (m3u_path.get_length() > 0 && m3u_path[m3u_path.get_length() - 1] != '\\') m3u_path << "\\";
            m3u_path << m3u_name.c_str();

            abort_callback_impl abort;
            pfc::string8 m3u_uri;
            filesystem::g_get_canonical_path(m3u_path.get_ptr(), m3u_uri);
            try { filesystem::g_remove(m3u_uri.get_ptr(), abort); } catch (...) {}
            service_ptr_t<file> f;
            filesystem::g_open_write_new(f, m3u_uri.get_ptr(), abort);
            f->write_object(content.data(), content.size(), abort);
            console::printf("dsync: Wrote playlist: %s (%u entries)",
                m3u_path.get_ptr(), (unsigned)relative_paths.size());
        } catch (const std::exception& e) {
            console::printf("dsync: Failed to write playlist %s: %s",
                m3u_name.c_str(), e.what());
        }
    }

    // -----------------------------------------------------------------------
    // run_sync -- worker-thread entry point
    // -----------------------------------------------------------------------
    SyncResult SyncEngine::run_sync(const SyncPreset& preset,
                                     std::vector<TrackInfo>& tracks,
                                     threaded_process_status& status,
                                     abort_callback& abort) {
        SyncResult result;
        auto sync_start = std::chrono::steady_clock::now();
        console::printf("dsync: === Sync \"%s\": %u tracks ===",
            preset.name.get_ptr(), (unsigned)tracks.size());

        if (preset.output_path.is_empty()) { result.errors.push_back("Output path not set"); return result; }
        if (preset.encoder_cmd.is_empty())  { result.errors.push_back("Encoder command not set"); return result; }
        if (tracks.empty())                 { console::print("dsync: No tracks, nothing to do"); return result; }

        // --- Open WPD device if output is wpd:\ path ---
        WpdDevice wpd_dev;
        WpdDevice* wpd = nullptr;
        WpdPath wpd_parsed;  // kept in scope for Phase 2 reconnect

        if (is_wpd_path(preset.output_path.get_ptr())) {
            status.set_title("Connecting to device...");
            status.force_update();

            if (!parse_wpd_path(preset.output_path.get_ptr(), wpd_parsed)) {
                result.errors.push_back("Invalid wpd: path format");
                return result;
            }
            if (!wpd_dev.open(wpd_parsed.device_name)) {
                pfc::string8 e;
                e << "Device \"" << wide_to_utf8(wpd_parsed.device_name).c_str() << "\" not found or cannot be opened. Is it connected?";
                result.errors.push_back(e);
                return result;
            }
            // Navigate to (and create) the base output directory
            std::wstring base_id = wpd_dev.navigate(wpd_parsed.components, true);
            if (base_id.empty()) {
                result.errors.push_back("Failed to access output directory on device");
                return result;
            }
            wpd = &wpd_dev;
            console::printf("dsync: WPD device ready");
        } else {
            // Local path: ensure base output directory exists
            pfc::string8 d(preset.output_path); d.add_string("\\dummy");
            ensure_directory(d);
        }

        status.set_title("Opening cache...");
        status.force_update();

        CacheDB cache;
        if (!cache.open(preset.output_path.get_ptr(), wpd)) {
            result.errors.push_back("Failed to open cache database (check foobar2000 profile directory is writable)");
            return result;
        }

        path_set valid_outputs;
        // playlist_outputs: playlist_name → list of ABSOLUTE output paths
        // Stored as absolute so we can resolve the actual on-disk case later.
        std::map<std::string, std::vector<std::string>> playlist_outputs;
        path_set processed_outputs;

        // -----------------------------------------------------------------------
        // Phase 1: sequential pre-scan
        //   • Build valid_outputs / playlist_outputs for ALL tracks
        //   • Identify cache hits (skip) vs work items (encode)
        // -----------------------------------------------------------------------
        struct WorkItem {
            const TrackInfo* track;
            pfc::string8 out_path;
            std::string  native_src;
            int64_t mtime = 0, fsize = 0;
        };
        std::vector<WorkItem> work_items;

        status.set_title("Scanning tracks...");
        status.force_update();

        for (const auto& track : tracks) {
            abort.check();

            pfc::string8 out_path = build_output_path(preset, track);
            std::string out_std(out_path.get_ptr());

            valid_outputs.insert(out_std);
            // Store absolute path; relative path for m3u8 is resolved after encoding
            playlist_outputs[std::string(track.playlist_name.get_ptr())].push_back(out_std);

            if (processed_outputs.count(out_std)) continue;
            processed_outputs.insert(out_std);

            std::string native_src = fb2k_path_to_native(track.source_path.get_ptr());
            int64_t mtime = 0, fsize = 0;
            get_file_stats(native_src.c_str(), mtime, fsize);

            if (cache.is_up_to_date(native_src.c_str(), mtime, fsize,
                                     preset.encoder_cmd.get_ptr(), (int)preset.rg_mode, out_path.get_ptr())) {
                // Check file actually exists at destination
                bool exists_at_dest = false;
                if (wpd) {
                    std::string op(out_path.get_ptr());
                    size_t ls = op.find_last_of("\\/");
                    if (ls != std::string::npos) {
                        WpdPath fp;
                        if (parse_wpd_path(op.substr(0, ls).c_str(), fp)) {
                            std::wstring fid = wpd->navigate(fp.components, false);
                            if (!fid.empty()) {
                                std::wstring obj = wpd->find_child(fid, utf8_to_wide(op.substr(ls + 1)));
                                exists_at_dest = !obj.empty();
                            }
                        }
                    }
                } else {
                    try {
                        pfc::string8 out_uri;
                        filesystem::g_get_canonical_path(out_path.get_ptr(), out_uri);
                        abort_callback_impl dummy;
                        exists_at_dest = filesystem::g_exists(out_uri.get_ptr(), dummy);
                    } catch (...) {}
                }

                if (exists_at_dest) {
                    console::printf("dsync: Skipped (cached): %s", track.relative_path.get_ptr());
                    result.skipped_files.push_back(out_path);
                    continue;
                }
            }

            work_items.push_back({ &track, out_path, native_src, mtime, fsize });
        }

        console::printf("dsync: %u to encode, %u skipped",
            (unsigned)work_items.size(), (unsigned)result.skipped_files.size());

        // -----------------------------------------------------------------------
        // Phase 2: parallel encoding
        // -----------------------------------------------------------------------
        if (!work_items.empty()) {
            const unsigned NTHREADS = (std::max)(1u,
                (unsigned)std::thread::hardware_concurrency());
            console::printf("dsync: Encoding with %u thread(s)", NTHREADS);

            // Per-thread current track name (written by workers, read by status loop)
            std::vector<std::string> thread_track(NTHREADS);
            std::mutex thread_track_mtx;

            // Per-result storage
            struct EncResult {
                bool success = false;
                pfc::string8 error;
                std::wstring wpd_temp_path;  // non-empty = WPD deferred transfer pending
                std::atomic<bool> done{false};
                EncResult() = default;
                EncResult(const EncResult&) {}  // atomic is not copyable; default is fine
            };
            std::vector<EncResult> enc_results(work_items.size());

            std::mutex copy_mutex;   // guards: WPD navigate/copy + ensure_directory
            std::mutex cache_mutex;  // guards: cache.update_entry + interim_sync_count
            unsigned interim_sync_count = 0;

            std::atomic<size_t> next_wi{0};
            std::atomic<size_t> done_wi{0};

            // Workers: null status (progress managed by status loop below)
            struct NullStatus : threaded_process_status {} null_status;

            auto worker_fn = [&](unsigned tid) {
                // Workers handle encoding only.
                // WPD transfers are done serially by the run_sync thread after encoding
                // to avoid COM apartment issues (WpdDevice lives on the run_sync thread).
                while (!abort.is_aborting()) {
                    size_t wi = next_wi.fetch_add(1);
                    if (wi >= work_items.size()) break;

                    auto& item = work_items[wi];
                    {
                        std::lock_guard<std::mutex> lk(thread_track_mtx);
                        thread_track[tid] = std::string(item.track->relative_path.get_ptr());
                    }

                    pfc::string8 err;
                    bool ok = false;
                    std::wstring wpd_temp;
                    try {
                        // For WPD paths: encode+tags+artwork to temp file only (deferred transfer)
                        // For local paths: encode+copy to final destination as usual
                        ok = encode_track(*item.track, preset, item.out_path,
                                          null_status, abort, err,
                                          wpd, &copy_mutex,
                                          wpd ? &wpd_temp : nullptr);
                    } catch (const exception_aborted&) {
                        // Abort requested: exit worker cleanly without crashing
                        std::lock_guard<std::mutex> lk(thread_track_mtx);
                        thread_track[tid].clear();
                        return;
                    } catch (const std::exception& e) {
                        err = e.what();
                    }

                    if (ok) {
                        if (wpd_temp.empty()) {
                            // Local path: update cache now
                            std::lock_guard<std::mutex> lk(cache_mutex);
                            cache.update_entry(item.native_src.c_str(), item.mtime, item.fsize,
                                               preset.encoder_cmd.get_ptr(), (int)preset.rg_mode,
                                               item.out_path.get_ptr());
                            if (++interim_sync_count >= 100) {
                                interim_sync_count = 0;
                                cache.flush_to_device(wpd);
                            }
                        }
                        // WPD deferred: cache updated in Phase 2 after transfer
                    } else {
                        // Build full error message and log immediately
                        pfc::string8 full_err;
                        full_err << "[" << item.track->playlist_name << "] "
                                 << "Error encoding " << item.track->source_path
                                 << ": " << err;
                        console::printf("dsync: ERROR: %s", full_err.get_ptr());
                        err = full_err;
                    }

                    enc_results[wi].success      = ok;
                    enc_results[wi].error        = err;
                    enc_results[wi].wpd_temp_path = wpd_temp;
                    enc_results[wi].done         = true;
                    done_wi.fetch_add(1);

                    {
                        std::lock_guard<std::mutex> lk(thread_track_mtx);
                        thread_track[tid].clear();
                    }
                }
            };

            std::vector<std::thread> threads;
            threads.reserve(NTHREADS);
            for (unsigned i = 0; i < NTHREADS; i++)
                threads.emplace_back(worker_fn, i);

            // Status loop on the original worker thread
            const t_size grand_total = (t_size)(work_items.size() + result.skipped_files.size());
            while (done_wi.load() < work_items.size() && !abort.is_aborting()) {
                t_size dc = (t_size)done_wi.load();

                // Snapshot active tracks under lock
                std::vector<std::pair<unsigned, std::string>> active; // tid, relative_path
                {
                    std::lock_guard<std::mutex> lk(thread_track_mtx);
                    for (unsigned i = 0; i < NTHREADS; i++) {
                        if (!thread_track[i].empty())
                            active.emplace_back(i, thread_track[i]);
                    }
                }

                // Helper: extract filename from relative path (after last \ or /)
                auto basename = [](const std::string& rel) -> std::string {
                    size_t p = rel.find_last_of("/\\");
                    return (p == std::string::npos) ? rel : rel.substr(p + 1);
                };

                // Title: count summary only
                {
                    pfc::string8 title;
                    title << "Encoding "
                          << (int)(dc + result.skipped_files.size())
                          << "/" << (int)grand_total;
                    if (result.skipped_files.size() > 0)
                        title << "  (" << (int)result.skipped_files.size() << " skipped)";
                    status.set_title(title.get_ptr());
                }

                // Item: one line per active thread, separated by \n
                // (the dialog's item control is resized in on_init to fit)
                {
                    pfc::string8 item;
                    for (auto& [tid, rel] : active) {
                        if (item.get_length() > 0) item << "\n";
                        if (NTHREADS > 1)
                            item << "[" << (int)(tid + 1) << "] ";
                        item << basename(rel).c_str();
                    }
                    if (item.is_empty()) item = "Processing...";
                    status.set_item(item.get_ptr());
                }

                status.set_progress(dc, (t_size)work_items.size());
                status.force_update();
                Sleep(100);
            }

            for (auto& t : threads) t.join();

            // --- Phase 1 result collection ---
            // Local paths: encoding+copy done by workers → collect now
            // WPD paths:   encoding to temp done by workers → collect errors, defer transfers
            for (size_t i = 0; i < work_items.size(); i++) {
                if (!enc_results[i].done) continue;  // aborted before processing
                if (!enc_results[i].success) {
                    result.errors.push_back(enc_results[i].error);
                } else if (enc_results[i].wpd_temp_path.empty()) {
                    // Local path: done
                    result.encoded_files.push_back(work_items[i].out_path);
                }
                // WPD deferred items handled below
            }

            // --- Phase 2: Serial WPD transfers (run_sync thread owns WpdDevice/COM) ---
            if (wpd) {
                // Count pending transfers for progress
                size_t total_xfer = 0;
                for (size_t i = 0; i < work_items.size(); i++)
                    if (enc_results[i].done && enc_results[i].success &&
                        !enc_results[i].wpd_temp_path.empty())
                        total_xfer++;

                console::printf("dsync/wpd: Phase 2: transferring %u file(s) to device", (unsigned)total_xfer);
                status.set_title("Transferring to device...");
                status.force_update();

                unsigned interim_wpd_count = 0;
                size_t done_xfer = 0;

                for (size_t i = 0; i < work_items.size(); i++) {
                    if (!enc_results[i].done || !enc_results[i].success) continue;
                    if (enc_results[i].wpd_temp_path.empty()) continue;

                    if (abort.is_aborting()) {
                        // Clean up remaining temp files and stop
                        for (size_t j = i; j < work_items.size(); j++)
                            if (!enc_results[j].wpd_temp_path.empty())
                                DeleteFileW(enc_results[j].wpd_temp_path.c_str());
                        break;
                    }

                    auto& item = work_items[i];
                    std::string out_std(item.out_path.get_ptr());
                    size_t last_sep = out_std.find_last_of("\\/");
                    std::string filename_str = out_std.substr(last_sep + 1);
                    std::string folder_str   = out_std.substr(0, last_sep);

                    WpdPath folder_parsed;
                    if (!parse_wpd_path(folder_str.c_str(), folder_parsed)) {
                        DeleteFileW(enc_results[i].wpd_temp_path.c_str());
                        pfc::string8 e;
                        e << "[" << item.track->playlist_name << "] Invalid WPD path: " << item.out_path;
                        result.errors.push_back(e);
                        console::printf("dsync: TRANSFER ERROR: %s", e.get_ptr());
                        done_xfer++;
                        continue;
                    }

                    status.set_item(filename_str.c_str());
                    status.set_progress((t_size)done_xfer, (t_size)total_xfer);
                    status.force_update();

                    bool transfer_ok = false;
                    for (int attempt = 0; attempt <= 3; attempt++) {
                        if (attempt == 1) {
                            console::printf("dsync/wpd: Retry 1 for %s (wait 2s)...", filename_str.c_str());
                            Sleep(2000);
                        } else if (attempt == 2) {
                            console::printf("dsync/wpd: Retry 2 for %s (wait 4s)...", filename_str.c_str());
                            Sleep(4000);
                        } else if (attempt == 3) {
                            console::printf("dsync/wpd: Reconnecting device for retry 3...");
                            wpd_dev.close();
                            Sleep(3000);
                            if (!wpd_dev.open(wpd_parsed.device_name)) {
                                console::printf("dsync/wpd: Reconnect failed");
                                break;
                            }
                            wpd = &wpd_dev;
                            console::printf("dsync/wpd: Reconnected, retrying...");
                        }

                        std::wstring folder_id = wpd->navigate(folder_parsed.components, true);
                        if (folder_id.empty()) {
                            console::printf("dsync/wpd: Failed to create folder, will retry");
                            continue;
                        }
                        if (wpd->copy_file_to(folder_id, enc_results[i].wpd_temp_path,
                                               utf8_to_wide(filename_str))) {
                            transfer_ok = true;
                            break;
                        }
                        console::printf("dsync/wpd: Transfer failed, will retry");
                    }

                    DeleteFileW(enc_results[i].wpd_temp_path.c_str());

                    if (transfer_ok) {
                        cache.update_entry(item.native_src.c_str(), item.mtime, item.fsize,
                                           preset.encoder_cmd.get_ptr(), (int)preset.rg_mode,
                                           item.out_path.get_ptr());
                        if (++interim_wpd_count >= 100) {
                            interim_wpd_count = 0;
                            cache.flush_to_device(wpd);
                        }
                        result.encoded_files.push_back(item.out_path);
                        console::printf("dsync: Transferred (wpd): %s", item.out_path.get_ptr());
                    } else {
                        pfc::string8 full_err;
                        full_err << "[" << item.track->playlist_name << "] "
                                 << "Transfer failed: " << item.out_path;
                        result.errors.push_back(full_err);
                        console::printf("dsync: TRANSFER ERROR: %s", full_err.get_ptr());
                    }
                    done_xfer++;
                }
            }
        }

        status.set_title("Writing playlists...");
        status.force_update();

        // Compute output_dir prefix for stripping absolute paths to relative.
        std::string odir_prefix(preset.output_path.get_ptr());
        while (!odir_prefix.empty() &&
               (odir_prefix.back() == '\\' || odir_prefix.back() == '/'))
            odir_prefix.pop_back();
        odir_prefix += '\\';   // ensure trailing separator

        for (const auto& [pl, abs_paths] : playlist_outputs) {
            std::vector<pfc::string8> rel_paths;
            rel_paths.reserve(abs_paths.size());

            for (const auto& abs : abs_paths) {
                std::string resolved = abs;

                if (!wpd) {
                    // Resolve actual on-disk case (e.g. "aki\" → "Aki\" if that dir exists).
                    // GetLongPathNameW returns the real name as stored on the filesystem.
                    int wlen = MultiByteToWideChar(CP_UTF8, 0, abs.c_str(), -1, nullptr, 0);
                    std::wstring wabs(wlen, L'\0');
                    MultiByteToWideChar(CP_UTF8, 0, abs.c_str(), -1, &wabs[0], wlen);
                    wabs.resize(wabs.size() - 1);   // strip null terminator

                    wchar_t long_buf[32768];
                    if (GetLongPathNameW(wabs.c_str(), long_buf, (DWORD)std::size(long_buf)) > 0) {
                        int u8len = WideCharToMultiByte(CP_UTF8, 0, long_buf, -1,
                                                        nullptr, 0, nullptr, nullptr);
                        std::string u8(u8len - 1, '\0');
                        WideCharToMultiByte(CP_UTF8, 0, long_buf, -1,
                                            &u8[0], u8len, nullptr, nullptr);
                        resolved = u8;
                    }
                }

                // Strip output_dir prefix to get relative path for m3u8
                pfc::string8 rel;
                if (resolved.size() > odir_prefix.size() &&
                    _strnicmp(resolved.c_str(), odir_prefix.c_str(), odir_prefix.size()) == 0) {
                    rel = resolved.substr(odir_prefix.size()).c_str();
                } else {
                    rel = resolved.c_str();  // fallback: keep full path
                }
                rel_paths.push_back(rel);
            }

            write_playlist_file(preset.output_path, pfc::string8(pl.c_str()), rel_paths, wpd);
        }

        // Build set of .m3u8 filenames that belong to the current sync config.
        path_set valid_m3u_names;
        for (const auto& [pl, _] : playlist_outputs) {
            std::string m3u_name = std::string(sanitize_filename(pl.c_str()).get_ptr()) + ".m3u8";
            valid_m3u_names.insert(m3u_name);
        }

        status.set_title("Cleaning up...");
        status.force_update();
        result.deleted_files = cleanup_orphans(preset.output_path, valid_outputs, valid_m3u_names, cache, wpd);

        // Write cache DB back to device if output is a remote (wpd:\) path
        status.set_title("Saving cache...");
        status.force_update();
        cache.sync_to_device(abort, wpd);

        auto sync_end = std::chrono::steady_clock::now();
        result.elapsed_seconds = std::chrono::duration<double>(sync_end - sync_start).count();
        int mins = (int)result.elapsed_seconds / 60;
        double secs = result.elapsed_seconds - mins * 60;
        console::printf("dsync: === Done: %u encoded, %u skipped, %u deleted, %u errors (elapsed %d:%05.2f) ===",
            (unsigned)result.encoded_files.size(), (unsigned)result.skipped_files.size(),
            (unsigned)result.deleted_files.size(), (unsigned)result.errors.size(),
            mins, secs);
        return result;
    }

    // -----------------------------------------------------------------------
    // Result dialog
    // -----------------------------------------------------------------------
    static pfc::string8 build_result_log(const SyncResult& result) {
        pfc::string8 log;
        log << "=== Sync Complete ===\r\n\r\n";
        if (!result.encoded_files.empty()) {
            log << "--- Newly Encoded (" << (int)result.encoded_files.size() << ") ---\r\n";
            for (const auto& f : result.encoded_files) log << "  " << f << "\r\n";
            log << "\r\n";
        }
        if (!result.deleted_files.empty()) {
            log << "--- Deleted (" << (int)result.deleted_files.size() << ") ---\r\n";
            for (const auto& f : result.deleted_files) log << "  " << f << "\r\n";
            log << "\r\n";
        }
        if (!result.skipped_files.empty()) {
            log << "--- Skipped (Up-to-date) (" << (int)result.skipped_files.size() << ") ---\r\n";
            log << "  (files with no changes)\r\n\r\n";
        }
        if (!result.errors.empty()) {
            log << "--- Errors (" << (int)result.errors.size() << ") ---\r\n";
            for (const auto& e : result.errors) log << "  " << e << "\r\n";
            log << "\r\n";
        }
        int mins = (int)result.elapsed_seconds / 60;
        double secs = result.elapsed_seconds - mins * 60;
        char elapsed_buf[32];
        sprintf_s(elapsed_buf, "%d:%05.2f", mins, secs);
        log << "Total: " << (int)result.encoded_files.size() << " encoded, "
            << (int)result.skipped_files.size() << " skipped, "
            << (int)result.deleted_files.size() << " deleted, "
            << (int)result.errors.size() << " errors\r\n"
            << "Elapsed: " << elapsed_buf << "\r\n";
        return log;
    }

    static INT_PTR CALLBACK ResultDlgProc(HWND hDlg, UINT msg, WPARAM wParam, LPARAM lParam) {
        switch (msg) {
        case WM_INITDIALOG: {
            const char* t = reinterpret_cast<const char*>(lParam);
            if (t) {
                int len = MultiByteToWideChar(CP_UTF8, 0, t, -1, nullptr, 0);
                std::wstring wt(len, 0);
                MultiByteToWideChar(CP_UTF8, 0, t, -1, wt.data(), len);
                SetDlgItemTextW(hDlg, IDC_RESULT_LOG, wt.c_str());
            }
            RECT rp, rd;
            GetWindowRect(GetParent(hDlg), &rp);
            GetWindowRect(hDlg, &rd);
            SetWindowPos(hDlg, nullptr,
                rp.left + ((rp.right  - rp.left) - (rd.right  - rd.left)) / 2,
                rp.top  + ((rp.bottom - rp.top)  - (rd.bottom - rd.top))  / 2,
                0, 0, SWP_NOSIZE | SWP_NOZORDER);
            return TRUE;
        }
        case WM_COMMAND:
            if (LOWORD(wParam) == IDC_RESULT_CLOSE || LOWORD(wParam) == IDCANCEL)
                EndDialog(hDlg, 0);
            return TRUE;
        case WM_CLOSE:
            EndDialog(hDlg, 0);
            return TRUE;
        }
        return FALSE;
    }

    void SyncEngine::show_result_dialog(const SyncResult& result, HWND parent) {
        static pfc::string8 s_log;
        s_log = build_result_log(result);
        DialogBoxParamW(core_api::get_my_instance(), MAKEINTRESOURCEW(IDD_SYNC_RESULT),
            parent, ResultDlgProc, (LPARAM)s_log.get_ptr());
    }

} // namespace dsync
