#pragma once
#include "stdafx.h"

namespace dsync {

    // ReplayGain processing mode for sync
    enum class RGMode : int {
        Keep = 0,       // Keep RG tags as-is
        Strip = 1,      // Remove RG tags
        Apply = 2       // Apply RG to waveform then remove tags
    };

    struct SyncPreset {
        pfc::string8 name;
        std::vector<pfc::string8> playlist_names;  // names of playlists to sync
        pfc::string8 output_path;                  // output directory
        pfc::string8 output_ext;                   // output file extension (e.g., "mp3")
        pfc::string8 encoder_cmd;                  // encoder command template
        RGMode rg_mode = RGMode::Keep;

        void reset() {
            name = "";
            playlist_names.clear();
            output_path = "";
            output_ext = "mp3";
            encoder_cmd = "";
            rg_mode = RGMode::Keep;
        }
    };

    class SyncConfig {
    public:
        static SyncConfig& get();

        size_t get_preset_count() const { return m_presets.size(); }
        const SyncPreset& get_preset(size_t index) const { return m_presets[index]; }
        SyncPreset& get_preset_mut(size_t index) { return m_presets[index]; }

        void add_preset(const SyncPreset& preset);
        void remove_preset(size_t index);
        void set_presets(const std::vector<SyncPreset>& presets);
        const std::vector<SyncPreset>& get_presets() const { return m_presets; }

        // Serialization
        void serialize(stream_writer* writer, abort_callback& abort) const;
        void deserialize(stream_reader* reader, abort_callback& abort);

    private:
        std::vector<SyncPreset> m_presets;
    };

    // cfg_var wrapper for persistent storage
    class cfg_sync_config : public cfg_var {
    public:
        cfg_sync_config(const GUID& guid);

        SyncConfig& get_config() { return m_config; }
        const SyncConfig& get_config() const { return m_config; }

    protected:
        void get_data_raw(stream_writer* p_stream, abort_callback& p_abort) override;
        void set_data_raw(stream_reader* p_stream, t_size p_sizehint, abort_callback& p_abort) override;

    private:
        SyncConfig m_config;
    };

    // Global config instance
    cfg_sync_config& get_cfg();

} // namespace dsync
