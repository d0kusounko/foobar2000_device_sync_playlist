#include "stdafx.h"
#include "config.h"
#include "sync_engine.h"
#include "resource.h"

namespace dsync {

    // GUIDs for menu
    static const GUID guid_mainmenu_group = { 0xb1c2d3e4, 0xf5a6, 0x7890, { 0x12, 0x34, 0x56, 0x78, 0x90, 0xab, 0xcd, 0xef } };
    static const GUID guid_mainmenu_cmd   = { 0xc2d3e4f5, 0xa6b7, 0x8901, { 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef, 0x01 } };
    static const GUID guid_settings_cmd   = { 0xd3e4f5a6, 0xb7c8, 0x9012, { 0x34, 0x56, 0x78, 0x9a, 0xbc, 0xde, 0xf0, 0x12 } };

    // No separate popup group needed -- the dynamic node itself provides the "Sync Playlist"
    // submenu directly under File.  Having a group here caused "Sync Playlist > Sync Playlist".

    // EnumChildWindows helper
    struct ChildWndInfo { HWND hwnd; RECT rect; wchar_t cls[64]; };
    static BOOL CALLBACK collect_child_windows(HWND child, LPARAM lp) {
        auto* vec = reinterpret_cast<std::vector<ChildWndInfo>*>(lp);
        ChildWndInfo info;
        info.hwnd = child;
        GetWindowRect(child, &info.rect);
        GetClassNameW(child, info.cls, 64);
        vec->push_back(info);
        return TRUE;
    }

    // threaded_process_callback -- receives pre-collected tracks from main thread
    class sync_thread_callback : public threaded_process_callback {
    public:
        sync_thread_callback(const SyncPreset& preset, std::vector<SyncEngine::TrackInfo> tracks)
            : m_preset(preset), m_tracks(std::move(tracks)) {}

        void on_init(HWND wnd) override {
            // Resize the item-text static control so it can display one line
            // per encoding thread (up to 4).
            unsigned nthreads = (std::max)(1u,
                (unsigned)std::thread::hardware_concurrency());
            if (nthreads <= 1) return;
            int extra_lines = (std::min)((int)nthreads - 1, 15);

            std::vector<ChildWndInfo> children;
            EnumChildWindows(wnd, collect_child_windows,
                             reinterpret_cast<LPARAM>(&children));

            // Find the progress bar
            HWND progress_hwnd = nullptr;
            RECT progress_rect = {};
            for (auto& c : children) {
                if (_wcsicmp(c.cls, L"msctls_progress32") == 0) {
                    progress_hwnd = c.hwnd;
                    progress_rect = c.rect;
                    break;
                }
            }
            if (!progress_hwnd) return;

            // The item-text static is the one whose bottom edge is closest
            // to the progress bar (i.e. directly above it).
            HWND item_hwnd = nullptr;
            RECT item_rect = {};
            for (auto& c : children) {
                if (_wcsicmp(c.cls, L"Static") == 0 &&
                    c.rect.top < progress_rect.top) {
                    if (!item_hwnd || c.rect.bottom > item_rect.bottom) {
                        item_hwnd = c.hwnd;
                        item_rect = c.rect;
                    }
                }
            }
            if (!item_hwnd) return;

            // Measure line height from the control's font
            int line_height = 16;
            HFONT hFont = (HFONT)SendMessage(item_hwnd, WM_GETFONT, 0, 0);
            if (hFont) {
                HDC hdc = GetDC(item_hwnd);
                HFONT old_font = (HFONT)SelectObject(hdc, hFont);
                TEXTMETRIC tm;
                if (GetTextMetrics(hdc, &tm))
                    line_height = tm.tmHeight + tm.tmExternalLeading;
                SelectObject(hdc, old_font);
                ReleaseDC(item_hwnd, hdc);
            }
            int extra_h = extra_lines * line_height;

            // Set style to SS_LEFT (supports \n) and remove ellipsis
            LONG style = GetWindowLongW(item_hwnd, GWL_STYLE);
            style = (style & ~SS_TYPEMASK) | SS_LEFT;
            style &= ~SS_ELLIPSISMASK;
            SetWindowLongW(item_hwnd, GWL_STYLE, style);

            // Make the item control taller
            POINT item_pt = { item_rect.left, item_rect.top };
            ScreenToClient(wnd, &item_pt);
            SetWindowPos(item_hwnd, nullptr, item_pt.x, item_pt.y,
                         item_rect.right - item_rect.left,
                         (item_rect.bottom - item_rect.top) + extra_h,
                         SWP_NOZORDER);

            // Push every control at or below the old item bottom downward
            int threshold = item_rect.bottom;
            for (auto& c : children) {
                if (c.hwnd == item_hwnd) continue;
                if (c.rect.top >= threshold) {
                    POINT pt = { c.rect.left, c.rect.top };
                    ScreenToClient(wnd, &pt);
                    SetWindowPos(c.hwnd, nullptr, pt.x, pt.y + extra_h,
                                 c.rect.right - c.rect.left,
                                 c.rect.bottom - c.rect.top,
                                 SWP_NOZORDER);
                }
            }

            // Enlarge the dialog
            RECT dlg_rect;
            GetWindowRect(wnd, &dlg_rect);
            SetWindowPos(wnd, nullptr, 0, 0,
                         dlg_rect.right - dlg_rect.left,
                         (dlg_rect.bottom - dlg_rect.top) + extra_h,
                         SWP_NOMOVE | SWP_NOZORDER);
        }

        void run(threaded_process_status& status, abort_callback& abort) override {
            m_result = SyncEngine::run_sync(m_preset, m_tracks, status, abort);
        }

        void on_done(HWND /*wnd*/, bool was_aborted) override {
            if (!was_aborted) {
                SyncEngine::show_result_dialog(m_result, core_api::get_main_window());
            }
        }

    private:
        SyncPreset m_preset;
        std::vector<SyncEngine::TrackInfo> m_tracks;
        SyncResult m_result;
    };

    // Run sync for the given preset index.
    // Called on the main thread -- collects tracks here, then launches worker.
    static void run_sync_async(size_t preset_index) {
        auto& config = get_cfg().get_config();
        if (preset_index >= config.get_preset_count()) return;

        SyncPreset preset = config.get_preset(preset_index);

        // Collect tracks on the main thread (playlist_manager is main-thread only)
        auto tracks = SyncEngine::collect_tracks(preset);

        auto callback = fb2k::service_new<sync_thread_callback>(preset, std::move(tracks));

        pfc::string8 title;
        title << "Syncing: " << preset.name;

        threaded_process::g_run_modeless(
            callback,
            threaded_process::flag_show_abort | threaded_process::flag_show_progress | threaded_process::flag_show_item,
            core_api::get_main_window(),
            title
        );
    }

    // -----------------------------------------------------------------------
    // Dynamic menu nodes
    // -----------------------------------------------------------------------
    class preset_command : public mainmenu_node_command {
    public:
        preset_command(size_t index, const pfc::string8& name) : m_index(index), m_name(name) {}

        void get_display(pfc::string_base& text, t_uint32& flags) override {
            flags = 0;
            text = m_name;
        }

        void execute(service_ptr_t<service_base>) override {
            run_sync_async(m_index);
        }

        GUID get_guid() override {
            uint32_t h = (uint32_t)m_index;
            auto api = hasher_md5::get();
            hasher_md5_state state;
            api->initialize(state);
            api->process(state, &h, sizeof(h));
            return api->get_result_guid(state);
        }

        bool get_description(pfc::string_base& out) override {
            out = PFC_string_formatter() << "Sync playlist preset: " << m_name;
            return true;
        }

    private:
        size_t m_index;
        pfc::string8 m_name;
    };

    class settings_command : public mainmenu_node_command {
    public:
        void get_display(pfc::string_base& text, t_uint32& flags) override { flags = 0; text = "Settings..."; }

        void execute(service_ptr_t<service_base>) override {
            static constexpr GUID guid_our_prefs = { 0xf3a1b2c3, 0xd4e5, 0x6789, { 0xab, 0xcd, 0xef, 0x01, 0x23, 0x45, 0x67, 0x89 } };
            ui_control::get()->show_preferences(guid_our_prefs);
        }

        GUID get_guid() override { return guid_settings_cmd; }

        bool get_description(pfc::string_base& out) override {
            out = "Open Device Sync Playlist settings";
            return true;
        }
    };

    class sync_menu_group : public mainmenu_node_group {
    public:
        sync_menu_group() {
            auto& config = get_cfg().get_config();
            size_t count = config.get_preset_count();
            for (size_t i = 0; i < count; i++)
                m_children.push_back(fb2k::service_new<preset_command>(i, config.get_preset(i).name));
            if (count > 0)
                m_children.push_back(fb2k::service_new<mainmenu_node_separator>());
            m_children.push_back(fb2k::service_new<settings_command>());
        }

        void get_display(pfc::string_base& text, t_uint32& flags) override { flags = 0; text = "Sync Playlist"; }
        t_size get_children_count() override { return m_children.size(); }
        mainmenu_node::ptr get_child(t_size index) override { return m_children[index]; }

    private:
        std::vector<mainmenu_node::ptr> m_children;
    };

    class mainmenu_sync : public mainmenu_commands_v2 {
    public:
        t_uint32 get_command_count() override { return 1; }
        GUID get_command(t_uint32) override { return guid_mainmenu_cmd; }
        void get_name(t_uint32, pfc::string_base& p_out) override { p_out = "Sync Playlist"; }

        bool get_description(t_uint32, pfc::string_base& p_out) override {
            p_out = "Sync playlists to external device";
            return true;
        }

        GUID get_parent() override { return mainmenu_groups::file; }

        void execute(t_uint32, service_ptr_t<service_base>) override {
            if (get_cfg().get_config().get_preset_count() > 0)
                run_sync_async(0);
        }

        bool is_command_dynamic(t_uint32) override { return true; }
        mainmenu_node::ptr dynamic_instantiate(t_uint32) override {
            return fb2k::service_new<sync_menu_group>();
        }
    };

    static service_factory_single_t<mainmenu_sync> g_mainmenu_sync;

} // namespace dsync
