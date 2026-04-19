#include "stdafx.h"
#include "config.h"

namespace dsync {

    // Config version for forward compatibility
    static constexpr uint32_t CONFIG_VERSION = 1;

    SyncConfig& SyncConfig::get() {
        return get_cfg().get_config();
    }

    void SyncConfig::add_preset(const SyncPreset& preset) {
        m_presets.push_back(preset);
    }

    void SyncConfig::remove_preset(size_t index) {
        if (index < m_presets.size()) {
            m_presets.erase(m_presets.begin() + index);
        }
    }

    void SyncConfig::set_presets(const std::vector<SyncPreset>& presets) {
        m_presets = presets;
    }

    static void write_string(stream_writer* writer, const pfc::string8& str, abort_callback& abort) {
        uint32_t len = (uint32_t)str.get_length();
        writer->write_lendian_t(len, abort);
        if (len > 0) {
            writer->write(str.get_ptr(), len, abort);
        }
    }

    static void read_string(stream_reader* reader, pfc::string8& str, abort_callback& abort) {
        uint32_t len = 0;
        reader->read_lendian_t(len, abort);
        if (len > 0) {
            pfc::array_t<char> buf;
            buf.set_size(len);
            reader->read(buf.get_ptr(), len, abort);
            str.set_string(buf.get_ptr(), len);
        } else {
            str.reset();
        }
    }

    void SyncConfig::serialize(stream_writer* writer, abort_callback& abort) const {
        writer->write_lendian_t(CONFIG_VERSION, abort);
        uint32_t count = (uint32_t)m_presets.size();
        writer->write_lendian_t(count, abort);

        for (const auto& preset : m_presets) {
            write_string(writer, preset.name, abort);

            uint32_t pl_count = (uint32_t)preset.playlist_names.size();
            writer->write_lendian_t(pl_count, abort);
            for (const auto& pl : preset.playlist_names) {
                write_string(writer, pl, abort);
            }

            write_string(writer, preset.output_path, abort);
            write_string(writer, preset.output_ext, abort);
            write_string(writer, preset.encoder_cmd, abort);
            int32_t rg = (int32_t)preset.rg_mode;
            writer->write_lendian_t(rg, abort);
        }
    }

    void SyncConfig::deserialize(stream_reader* reader, abort_callback& abort) {
        m_presets.clear();

        uint32_t version = 0;
        reader->read_lendian_t(version, abort);
        if (version > CONFIG_VERSION) return; // Future version, skip

        uint32_t count = 0;
        reader->read_lendian_t(count, abort);

        for (uint32_t i = 0; i < count; i++) {
            SyncPreset preset;
            read_string(reader, preset.name, abort);

            uint32_t pl_count = 0;
            reader->read_lendian_t(pl_count, abort);
            for (uint32_t j = 0; j < pl_count; j++) {
                pfc::string8 pl_name;
                read_string(reader, pl_name, abort);
                preset.playlist_names.push_back(pl_name);
            }

            read_string(reader, preset.output_path, abort);
            read_string(reader, preset.output_ext, abort);
            read_string(reader, preset.encoder_cmd, abort);

            int32_t rg = 0;
            reader->read_lendian_t(rg, abort);
            preset.rg_mode = (RGMode)rg;

            m_presets.push_back(preset);
        }
    }

    // GUID for config storage
    // {A1B2C3D4-E5F6-7890-ABCD-EF1234567890}
    static constexpr GUID guid_cfg_sync = { 0xa1b2c3d4, 0xe5f6, 0x7890, { 0xab, 0xcd, 0xef, 0x12, 0x34, 0x56, 0x78, 0x90 } };

    cfg_sync_config::cfg_sync_config(const GUID& guid) : cfg_var(guid) {}

    void cfg_sync_config::get_data_raw(stream_writer* p_stream, abort_callback& p_abort) {
        m_config.serialize(p_stream, p_abort);
    }

    void cfg_sync_config::set_data_raw(stream_reader* p_stream, t_size p_sizehint, abort_callback& p_abort) {
        try {
            m_config.deserialize(p_stream, p_abort);
        } catch (...) {
            // Silently ignore deserialization errors
        }
    }

    static cfg_sync_config g_cfg(guid_cfg_sync);

    cfg_sync_config& get_cfg() {
        return g_cfg;
    }

} // namespace dsync
