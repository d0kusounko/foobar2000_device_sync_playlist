#include "stdafx.h"
#include "config.h"
#include "resource.h"

namespace dsync {

    // {F3A1B2C3-D4E5-6789-ABCD-EF0123456789}
    static constexpr GUID guid_preferences_page = { 0xf3a1b2c3, 0xd4e5, 0x6789, { 0xab, 0xcd, 0xef, 0x01, 0x23, 0x45, 0x67, 0x89 } };

    struct PrefsData {
        std::vector<SyncPreset> presets;  // working copy
        int current_preset = -1;
        bool updating_ui = false;
        preferences_page_callback::ptr callback;
    };

    // Helper: UTF-8 -> wide
    static std::wstring utf8_to_wide(const char* utf8) {
        if (!utf8 || !*utf8) return L"";
        int len = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
        std::wstring w(len, 0);
        MultiByteToWideChar(CP_UTF8, 0, utf8, -1, w.data(), len);
        return w;
    }

    // Helper: wide -> UTF-8
    static std::string wide_to_utf8(const wchar_t* wide) {
        if (!wide || !*wide) return "";
        int len = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
        std::string s(len, 0);
        WideCharToMultiByte(CP_UTF8, 0, wide, -1, s.data(), len, nullptr, nullptr);
        if (!s.empty() && s.back() == '\0') s.pop_back();
        return s;
    }

    // Helper: get text from dialog control as UTF-8
    static pfc::string8 get_dlg_text_utf8(HWND hDlg, int id) {
        wchar_t buf[4096] = {};
        GetDlgItemTextW(hDlg, id, buf, 4096);
        auto s = wide_to_utf8(buf);
        return pfc::string8(s.c_str());
    }

    // Helper: set dialog control text from UTF-8
    static void set_dlg_text_utf8(HWND hDlg, int id, const char* utf8) {
        auto w = utf8_to_wide(utf8);
        SetDlgItemTextW(hDlg, id, w.c_str());
    }

    static void populate_preset_list(HWND hDlg, PrefsData* data) {
        HWND hList = GetDlgItem(hDlg, IDC_PRESET_LIST);
        SendMessageW(hList, LB_RESETCONTENT, 0, 0);
        for (const auto& p : data->presets) {
            auto w = utf8_to_wide(p.name.get_ptr());
            SendMessageW(hList, LB_ADDSTRING, 0, (LPARAM)w.c_str());
        }
    }

    static void populate_playlist_list(HWND hDlg) {
        HWND hList = GetDlgItem(hDlg, IDC_PLAYLIST_LIST);
        ListView_DeleteAllItems(hList);

        auto plm = playlist_manager::get();
        t_size count = plm->get_playlist_count();
        for (t_size i = 0; i < count; i++) {
            pfc::string8 name;
            plm->playlist_get_name(i, name);
            auto w = utf8_to_wide(name.get_ptr());
            LVITEMW lvi = {};
            lvi.mask = LVIF_TEXT;
            lvi.iItem = (int)i;
            lvi.pszText = (LPWSTR)w.c_str();
            ListView_InsertItem(hList, &lvi);
        }
    }

    static void load_preset_to_ui(HWND hDlg, PrefsData* data, int index) {
        if (index < 0 || (size_t)index >= data->presets.size()) return;
        data->updating_ui = true;

        const auto& preset = data->presets[index];

        set_dlg_text_utf8(hDlg, IDC_OUTPUT_PATH, preset.output_path.get_ptr());
        set_dlg_text_utf8(hDlg, IDC_OUTPUT_EXT, preset.output_ext.get_ptr());
        set_dlg_text_utf8(hDlg, IDC_ENCODER_CMD, preset.encoder_cmd.get_ptr());

        SendDlgItemMessageW(hDlg, IDC_RG_MODE, CB_SETCURSEL, (WPARAM)(int)preset.rg_mode, 0);

        // Update playlist checkboxes
        HWND hPL = GetDlgItem(hDlg, IDC_PLAYLIST_LIST);
        auto plm = playlist_manager::get();
        t_size pl_count = plm->get_playlist_count();
        for (t_size i = 0; i < pl_count; i++) {
            pfc::string8 name;
            plm->playlist_get_name(i, name);
            bool checked = false;
            for (const auto& pn : preset.playlist_names) {
                if (strcmp(pn.get_ptr(), name.get_ptr()) == 0) {
                    checked = true;
                    break;
                }
            }
            ListView_SetCheckState(hPL, (int)i, checked);
        }

        data->updating_ui = false;
    }

    static void save_ui_to_preset(HWND hDlg, PrefsData* data, int index) {
        if (index < 0 || (size_t)index >= data->presets.size()) return;

        auto& preset = data->presets[index];
        preset.output_path = get_dlg_text_utf8(hDlg, IDC_OUTPUT_PATH);
        preset.output_ext = get_dlg_text_utf8(hDlg, IDC_OUTPUT_EXT);
        preset.encoder_cmd = get_dlg_text_utf8(hDlg, IDC_ENCODER_CMD);
        preset.rg_mode = (RGMode)SendDlgItemMessageW(hDlg, IDC_RG_MODE, CB_GETCURSEL, 0, 0);

        preset.playlist_names.clear();
        HWND hPL = GetDlgItem(hDlg, IDC_PLAYLIST_LIST);
        auto plm = playlist_manager::get();
        t_size pl_count = plm->get_playlist_count();
        for (t_size i = 0; i < pl_count; i++) {
            if (ListView_GetCheckState(hPL, (int)i)) {
                pfc::string8 name;
                plm->playlist_get_name(i, name);
                preset.playlist_names.push_back(name);
            }
        }
    }

    // Resize right-anchored controls to fit the current client width.
    // Called from WM_INITDIALOG and WM_SIZE.
    static void do_layout(HWND hDlg) {
        RECT rc;
        GetClientRect(hDlg, &rc);
        int W = rc.right;

        // Convert fixed DLU margins/sizes to pixels using the dialog's own mapping.
        // We only need a few key measurements.
        auto px = [&](int dlu_x, int dlu_y) -> POINT {
            RECT r = { dlu_x, dlu_y, dlu_x, dlu_y };
            MapDialogRect(hDlg, &r);
            return { r.left, r.top };
        };

        int right_margin  = px(4,  0).x;   // 4 DLU right margin
        int gap           = px(2,  0).x;   // 2 DLU gap between path edit and browse button

        // Get current rect of a control in dialog client coordinates
        auto ctrl_rect = [&](int id, RECT& out) {
            HWND h = GetDlgItem(hDlg, id);
            GetWindowRect(h, &out);
            // MapWindowPoints converts screen coords to dialog client coords
            MapWindowPoints(HWND_DESKTOP, hDlg, reinterpret_cast<POINT*>(&out), 2);
        };

        RECT r;
        int right_edge = W - right_margin;

        // IDC_PLAYLIST_LIST: stretch to right edge
        ctrl_rect(IDC_PLAYLIST_LIST, r);
        int playlist_new_w = right_edge - r.left;
        SetWindowPos(GetDlgItem(hDlg, IDC_PLAYLIST_LIST), nullptr,
            r.left, r.top, playlist_new_w, r.bottom - r.top,
            SWP_NOZORDER | SWP_NOACTIVATE);
        // Update column width to fill the listview (subtract scrollbar estimate)
        ListView_SetColumnWidth(GetDlgItem(hDlg, IDC_PLAYLIST_LIST), 0, playlist_new_w - 20);

        // IDC_OUTPUT_BROWSE: right-anchored (fixed width)
        ctrl_rect(IDC_OUTPUT_BROWSE, r);
        int browse_w = r.right - r.left;
        int browse_x = right_edge - browse_w;
        SetWindowPos(GetDlgItem(hDlg, IDC_OUTPUT_BROWSE), nullptr,
            browse_x, r.top, browse_w, r.bottom - r.top,
            SWP_NOZORDER | SWP_NOACTIVATE);

        // IDC_OUTPUT_PATH: stretch to just left of browse button
        ctrl_rect(IDC_OUTPUT_PATH, r);
        SetWindowPos(GetDlgItem(hDlg, IDC_OUTPUT_PATH), nullptr,
            r.left, r.top, browse_x - gap - r.left, r.bottom - r.top,
            SWP_NOZORDER | SWP_NOACTIVATE);

        // IDC_ENCODER_CMD: stretch to right edge
        ctrl_rect(IDC_ENCODER_CMD, r);
        SetWindowPos(GetDlgItem(hDlg, IDC_ENCODER_CMD), nullptr,
            r.left, r.top, right_edge - r.left, r.bottom - r.top,
            SWP_NOZORDER | SWP_NOACTIVATE);

        // IDC_RG_MODE: stretch to right edge (looks better with wider combo)
        ctrl_rect(IDC_RG_MODE, r);
        SetWindowPos(GetDlgItem(hDlg, IDC_RG_MODE), nullptr,
            r.left, r.top, right_edge - r.left, r.bottom - r.top,
            SWP_NOZORDER | SWP_NOACTIVATE);

        InvalidateRect(hDlg, nullptr, FALSE);
    }

    static INT_PTR CALLBACK PrefsDlgProc(HWND hDlg, UINT msg, WPARAM wParam, LPARAM lParam) {
        PrefsData* data = reinterpret_cast<PrefsData*>(GetWindowLongPtr(hDlg, DWLP_USER));

        switch (msg) {
        case WM_INITDIALOG: {
            data = reinterpret_cast<PrefsData*>(lParam);
            SetWindowLongPtr(hDlg, DWLP_USER, (LONG_PTR)data);

            // Init RG combo
            SendDlgItemMessageW(hDlg, IDC_RG_MODE, CB_ADDSTRING, 0, (LPARAM)L"Keep ReplayGain tags");
            SendDlgItemMessageW(hDlg, IDC_RG_MODE, CB_ADDSTRING, 0, (LPARAM)L"Strip ReplayGain tags");
            SendDlgItemMessageW(hDlg, IDC_RG_MODE, CB_ADDSTRING, 0, (LPARAM)L"Apply to waveform, then strip");

            // Init playlist listview with checkboxes
            HWND hPL = GetDlgItem(hDlg, IDC_PLAYLIST_LIST);
            ListView_SetExtendedListViewStyle(hPL, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT);
            LVCOLUMNW col = {};
            col.mask = LVCF_TEXT | LVCF_WIDTH;
            col.cx = 240;
            col.pszText = (LPWSTR)L"Playlist";
            ListView_InsertColumn(hPL, 0, &col);

            // Load config
            data->presets = get_cfg().get_config().get_presets();

            populate_preset_list(hDlg, data);
            populate_playlist_list(hDlg);

            if (!data->presets.empty()) {
                SendDlgItemMessageW(hDlg, IDC_PRESET_LIST, LB_SETCURSEL, 0, 0);
                data->current_preset = 0;
                load_preset_to_ui(hDlg, data, 0);
            }
            do_layout(hDlg);
            return TRUE;
        }

        case WM_SIZE:
            if (wParam != SIZE_MINIMIZED)
                do_layout(hDlg);
            return 0;

        case WM_COMMAND: {
            if (!data) break;
            int id = LOWORD(wParam);
            int code = HIWORD(wParam);

            if (id == IDC_PRESET_LIST && code == LBN_SELCHANGE) {
                // Save current before switching
                if (data->current_preset >= 0) {
                    save_ui_to_preset(hDlg, data, data->current_preset);
                }
                int sel = (int)SendDlgItemMessageW(hDlg, IDC_PRESET_LIST, LB_GETCURSEL, 0, 0);
                if (sel >= 0 && (size_t)sel < data->presets.size()) {
                    data->current_preset = sel;
                    load_preset_to_ui(hDlg, data, sel);
                }
            }
            else if (id == IDC_PRESET_ADD && code == BN_CLICKED) {
                if (data->current_preset >= 0) {
                    save_ui_to_preset(hDlg, data, data->current_preset);
                }
                SyncPreset p;
                p.name = "New Preset";
                p.output_ext = "mp3";
                data->presets.push_back(p);
                populate_preset_list(hDlg, data);
                int idx = (int)data->presets.size() - 1;
                SendDlgItemMessageW(hDlg, IDC_PRESET_LIST, LB_SETCURSEL, idx, 0);
                data->current_preset = idx;
                load_preset_to_ui(hDlg, data, idx);
                data->callback->on_state_changed();
            }
            else if (id == IDC_PRESET_REMOVE && code == BN_CLICKED) {
                int sel = (int)SendDlgItemMessageW(hDlg, IDC_PRESET_LIST, LB_GETCURSEL, 0, 0);
                if (sel >= 0 && (size_t)sel < data->presets.size()) {
                    data->presets.erase(data->presets.begin() + sel);
                    data->current_preset = -1;
                    populate_preset_list(hDlg, data);
                    if (!data->presets.empty()) {
                        int ns = (sel > 0) ? sel - 1 : 0;
                        SendDlgItemMessageW(hDlg, IDC_PRESET_LIST, LB_SETCURSEL, ns, 0);
                        data->current_preset = ns;
                        load_preset_to_ui(hDlg, data, ns);
                    }
                    data->callback->on_state_changed();
                }
            }
            else if (id == IDC_PRESET_RENAME && code == BN_CLICKED) {
                int sel = (int)SendDlgItemMessageW(hDlg, IDC_PRESET_LIST, LB_GETCURSEL, 0, 0);
                if (sel >= 0 && (size_t)sel < data->presets.size()) {
                    // Show rename dialog
                    static pfc::string8 s_rename_buf;
                    s_rename_buf = data->presets[sel].name;
                    INT_PTR ret = DialogBoxParamW(
                        core_api::get_my_instance(),
                        MAKEINTRESOURCEW(IDD_RENAME),
                        hDlg,
                        [](HWND hD, UINT m, WPARAM w, LPARAM l) -> INT_PTR {
                            switch (m) {
                            case WM_INITDIALOG: {
                                auto wname = utf8_to_wide(s_rename_buf.get_ptr());
                                SetDlgItemTextW(hD, IDC_RENAME_EDIT, wname.c_str());
                                SendDlgItemMessageW(hD, IDC_RENAME_EDIT, EM_SETSEL, 0, -1);
                                return TRUE;
                            }
                            case WM_COMMAND:
                                if (LOWORD(w) == IDOK) {
                                    wchar_t buf[256] = {};
                                    GetDlgItemTextW(hD, IDC_RENAME_EDIT, buf, 256);
                                    s_rename_buf = pfc::string8(wide_to_utf8(buf).c_str());
                                    EndDialog(hD, IDOK);
                                } else if (LOWORD(w) == IDCANCEL) {
                                    EndDialog(hD, IDCANCEL);
                                }
                                return TRUE;
                            case WM_CLOSE:
                                EndDialog(hD, IDCANCEL);
                                return TRUE;
                            }
                            return FALSE;
                        },
                        0);
                    if (ret == IDOK && s_rename_buf.get_length() > 0) {
                        data->presets[sel].name = s_rename_buf;
                        populate_preset_list(hDlg, data);
                        SendDlgItemMessageW(hDlg, IDC_PRESET_LIST, LB_SETCURSEL, sel, 0);
                        data->callback->on_state_changed();
                    }
                }
            }
            else if (id == IDC_OUTPUT_BROWSE && code == BN_CLICKED) {
                IFileOpenDialog* pDlg = nullptr;
                if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr,
                                               CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pDlg)))) {
                    DWORD opts = 0;
                    pDlg->GetOptions(&opts);
                    pDlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_PATHMUSTEXIST);
                    wchar_t cur[4096] = {};
                    GetDlgItemTextW(hDlg, IDC_OUTPUT_PATH, cur, 4096);
                    if (cur[0]) {
                        IShellItem* pInit = nullptr;
                        if (SUCCEEDED(SHCreateItemFromParsingName(cur, nullptr, IID_PPV_ARGS(&pInit)))) {
                            pDlg->SetFolder(pInit);
                            pInit->Release();
                        }
                    }
                    if (SUCCEEDED(pDlg->Show(hDlg))) {
                        IShellItem* pRes = nullptr;
                        if (SUCCEEDED(pDlg->GetResult(&pRes))) {
                            PWSTR pPath = nullptr;
                            if (SUCCEEDED(pRes->GetDisplayName(SIGDN_FILESYSPATH, &pPath))) {
                                SetDlgItemTextW(hDlg, IDC_OUTPUT_PATH, pPath);
                                CoTaskMemFree(pPath);
                            }
                            pRes->Release();
                        }
                    }
                    pDlg->Release();
                }
                if (!data->updating_ui) data->callback->on_state_changed();
            }
            else if ((id == IDC_OUTPUT_PATH || id == IDC_OUTPUT_EXT || id == IDC_ENCODER_CMD) && code == EN_CHANGE) {
                if (!data->updating_ui) data->callback->on_state_changed();
            }
            else if (id == IDC_RG_MODE && code == CBN_SELCHANGE) {
                if (!data->updating_ui) data->callback->on_state_changed();
            }
            return TRUE;
        }

        case WM_NOTIFY: {
            if (!data) break;
            NMHDR* nm = (NMHDR*)lParam;
            if (nm->idFrom == IDC_PLAYLIST_LIST && nm->code == LVN_ITEMCHANGED) {
                if (!data->updating_ui) data->callback->on_state_changed();
            }
            return 0;
        }
        }
        return FALSE;
    }

    class preferences_page_dsync : public preferences_page_v3 {
    public:
        const char* get_name() override { return "Device Sync Playlist"; }
        GUID get_guid() override { return guid_preferences_page; }
        GUID get_parent_guid() override { return preferences_page::guid_tools; }

        preferences_page_instance::ptr instantiate(HWND parent, preferences_page_callback::ptr callback) override {
            return fb2k::service_new<prefs_instance>(parent, callback);
        }

    private:
        class prefs_instance : public preferences_page_instance {
        public:
            prefs_instance(HWND parent, preferences_page_callback::ptr callback) : m_callback(callback) {
                m_data.callback = callback;
                m_hwnd = CreateDialogParamW(
                    core_api::get_my_instance(),
                    MAKEINTRESOURCEW(IDD_PREFERENCES),
                    parent,
                    PrefsDlgProc,
                    (LPARAM)&m_data
                );
            }

            fb2k::hwnd_t get_wnd() override { return m_hwnd; }

            t_uint32 get_state() override {
                t_uint32 state = preferences_state::resettable;
                if (has_changed()) state |= preferences_state::changed;
                return state;
            }

            void apply() override {
                if (m_data.current_preset >= 0) {
                    save_ui_to_preset(m_hwnd, &m_data, m_data.current_preset);
                }
                get_cfg().get_config().set_presets(m_data.presets);
                m_callback->on_state_changed();
            }

            void reset() override {
                m_data.presets.clear();
                m_data.current_preset = -1;
                populate_preset_list(m_hwnd, &m_data);
                m_callback->on_state_changed();
            }

        private:
            bool has_changed() {
                auto working = m_data.presets;
                if (m_data.current_preset >= 0 && (size_t)m_data.current_preset < working.size()) {
                    save_ui_to_preset(m_hwnd, &m_data, m_data.current_preset);
                    working = m_data.presets;
                }
                const auto& saved = get_cfg().get_config().get_presets();
                if (working.size() != saved.size()) return true;
                for (size_t i = 0; i < working.size(); i++) {
                    const auto& a = working[i];
                    const auto& b = saved[i];
                    if (strcmp(a.name.get_ptr(), b.name.get_ptr()) != 0) return true;
                    if (strcmp(a.output_path.get_ptr(), b.output_path.get_ptr()) != 0) return true;
                    if (strcmp(a.output_ext.get_ptr(), b.output_ext.get_ptr()) != 0) return true;
                    if (strcmp(a.encoder_cmd.get_ptr(), b.encoder_cmd.get_ptr()) != 0) return true;
                    if (a.rg_mode != b.rg_mode) return true;
                    if (a.playlist_names.size() != b.playlist_names.size()) return true;
                    for (size_t j = 0; j < a.playlist_names.size(); j++) {
                        if (strcmp(a.playlist_names[j].get_ptr(), b.playlist_names[j].get_ptr()) != 0) return true;
                    }
                }
                return false;
            }

            HWND m_hwnd = nullptr;
            PrefsData m_data;
            preferences_page_callback::ptr m_callback;
        };
    };

    static service_factory_single_t<preferences_page_dsync> g_preferences_factory;

} // namespace dsync
