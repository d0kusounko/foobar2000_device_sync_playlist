#include "stdafx.h"

// initguid.h must come before WPD headers so DEFINE_GUID actually emits definitions
#include <initguid.h>
#include <PortableDeviceApi.h>
#include <PortableDevice.h>

#include "wpd_transfer.h"

namespace dsync {

    // -----------------------------------------------------------------------
    // Utility
    // -----------------------------------------------------------------------

    bool is_wpd_path(const char* path) {
        if (!path) return false;
        return (_strnicmp(path, "wpd:\\", 5) == 0 || _strnicmp(path, "wpd:/", 5) == 0);
    }

    std::wstring utf8_to_wide(const std::string& utf8) {
        if (utf8.empty()) return {};
        int len = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
        if (len <= 0) return {};
        std::wstring wide(len - 1, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, &wide[0], len);
        return wide;
    }

    std::string wide_to_utf8(const std::wstring& wide) {
        if (wide.empty()) return {};
        int len = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (len <= 0) return {};
        std::string utf8(len - 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, &utf8[0], len, nullptr, nullptr);
        return utf8;
    }

    bool parse_wpd_path(const char* path, WpdPath& out) {
        if (!path) return false;
        std::string p(path);
        if (p.size() < 5) return false;

        // Skip "wpd:" prefix
        p = p.substr(4);
        while (!p.empty() && (p[0] == '\\' || p[0] == '/')) p = p.substr(1);
        while (!p.empty() && (p.back() == '\\' || p.back() == '/')) p.pop_back();
        if (p.empty()) return false;

        // Split by \ or /
        std::vector<std::string> parts;
        size_t start = 0;
        for (size_t i = 0; i <= p.size(); i++) {
            if (i == p.size() || p[i] == '\\' || p[i] == '/') {
                if (i > start) parts.push_back(p.substr(start, i - start));
                start = i + 1;
            }
        }
        if (parts.empty()) return false;

        out.device_name = utf8_to_wide(parts[0]);
        out.components.clear();
        for (size_t i = 1; i < parts.size(); i++)
            out.components.push_back(utf8_to_wide(parts[i]));
        return true;
    }

    // -----------------------------------------------------------------------
    // WpdDevice
    // -----------------------------------------------------------------------

    WpdDevice::WpdDevice() {}
    WpdDevice::~WpdDevice() { close(); }

    bool WpdDevice::open(const std::wstring& device_name) {
        close();

        HRESULT hr;

        // Ensure COM is initialized on this thread (worker threads may not have it)
        hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
            // Try STA if MTA fails
            hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        }
        m_com_initialized = (hr == S_OK); // only uninitialize if WE initialized it
        console::printf("dsync/wpd: CoInitializeEx result: 0x%08X", (unsigned)hr);

        // --- Enumerate portable devices ---
        IPortableDeviceManager* mgr = nullptr;
        hr = CoCreateInstance(CLSID_PortableDeviceManager, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(&mgr));
        if (FAILED(hr) || !mgr) {
            console::printf("dsync/wpd: Failed to create PortableDeviceManager: 0x%08X", (unsigned)hr);
            return false;
        }

        DWORD count = 0;
        hr = mgr->GetDevices(nullptr, &count);
        if (FAILED(hr) || count == 0) {
            console::printf("dsync/wpd: No portable devices found (count=%u, hr=0x%08X)",
                (unsigned)count, (unsigned)hr);
            mgr->Release();
            return false;
        }

        std::vector<LPWSTR> device_ids(count);
        hr = mgr->GetDevices(device_ids.data(), &count);
        if (FAILED(hr)) {
            console::printf("dsync/wpd: GetDevices failed: 0x%08X", (unsigned)hr);
            mgr->Release();
            return false;
        }

        // Find device by friendly name or description
        console::printf("dsync/wpd: Enumerating %u WPD devices...", (unsigned)count);
        LPWSTR matched_id = nullptr;
        for (DWORD i = 0; i < count; i++) {
            // Log raw device ID for debugging
            console::printf("dsync/wpd: Device[%u] ID: %.80s...",
                (unsigned)i, wide_to_utf8(std::wstring(device_ids[i])).c_str());

            // Get friendly name
            std::wstring friendly;
            DWORD name_len = 0;
            mgr->GetDeviceFriendlyName(device_ids[i], nullptr, &name_len);
            if (name_len > 0) {
                friendly.resize(name_len);
                mgr->GetDeviceFriendlyName(device_ids[i], &friendly[0], &name_len);
                while (!friendly.empty() && friendly.back() == L'\0') friendly.pop_back();
            }

            // Get description (fallback for MTP devices where friendly name may differ)
            std::wstring desc;
            DWORD desc_len = 0;
            mgr->GetDeviceDescription(device_ids[i], nullptr, &desc_len);
            if (desc_len > 0) {
                desc.resize(desc_len);
                mgr->GetDeviceDescription(device_ids[i], &desc[0], &desc_len);
                while (!desc.empty() && desc.back() == L'\0') desc.pop_back();
            }

            // Get manufacturer
            std::wstring mfr;
            DWORD mfr_len = 0;
            mgr->GetDeviceManufacturer(device_ids[i], nullptr, &mfr_len);
            if (mfr_len > 0) {
                mfr.resize(mfr_len);
                mgr->GetDeviceManufacturer(device_ids[i], &mfr[0], &mfr_len);
                while (!mfr.empty() && mfr.back() == L'\0') mfr.pop_back();
            }

            console::printf("dsync/wpd: Device[%u]: name=\"%s\" desc=\"%s\" mfr=\"%s\"",
                (unsigned)i, wide_to_utf8(friendly).c_str(),
                wide_to_utf8(desc).c_str(), wide_to_utf8(mfr).c_str());

            // Match on friendly name, description, or partial match
            if (!friendly.empty() && _wcsicmp(friendly.c_str(), device_name.c_str()) == 0) {
                matched_id = device_ids[i];
            } else if (!desc.empty() && _wcsicmp(desc.c_str(), device_name.c_str()) == 0) {
                matched_id = device_ids[i];
            } else if (!friendly.empty() && wcsstr(friendly.c_str(), device_name.c_str())) {
                matched_id = device_ids[i];
            } else if (!desc.empty() && wcsstr(desc.c_str(), device_name.c_str())) {
                matched_id = device_ids[i];
            }
        }

        // Refresh device list and retry if not found (device may need enumeration refresh)
        if (!matched_id) {
            mgr->RefreshDeviceList();
            DWORD count2 = 0;
            mgr->GetDevices(nullptr, &count2);
            if (count2 > count) {
                console::printf("dsync/wpd: Refresh found %u devices (was %u), retrying...",
                    (unsigned)count2, (unsigned)count);
                for (DWORD i = 0; i < count; i++) CoTaskMemFree(device_ids[i]);
                device_ids.resize(count2);
                count = count2;
                mgr->GetDevices(device_ids.data(), &count);
                for (DWORD i = 0; i < count; i++) {
                    std::wstring friendly;
                    DWORD nl = 0;
                    mgr->GetDeviceFriendlyName(device_ids[i], nullptr, &nl);
                    if (nl > 0) {
                        friendly.resize(nl);
                        mgr->GetDeviceFriendlyName(device_ids[i], &friendly[0], &nl);
                        while (!friendly.empty() && friendly.back() == L'\0') friendly.pop_back();
                    }
                    std::wstring desc;
                    DWORD dl = 0;
                    mgr->GetDeviceDescription(device_ids[i], nullptr, &dl);
                    if (dl > 0) {
                        desc.resize(dl);
                        mgr->GetDeviceDescription(device_ids[i], &desc[0], &dl);
                        while (!desc.empty() && desc.back() == L'\0') desc.pop_back();
                    }
                    console::printf("dsync/wpd: Retry[%u]: name=\"%s\" desc=\"%s\"",
                        (unsigned)i, wide_to_utf8(friendly).c_str(), wide_to_utf8(desc).c_str());
                    if ((!friendly.empty() && (_wcsicmp(friendly.c_str(), device_name.c_str()) == 0 ||
                                               wcsstr(friendly.c_str(), device_name.c_str()))) ||
                        (!desc.empty() && (_wcsicmp(desc.c_str(), device_name.c_str()) == 0 ||
                                           wcsstr(desc.c_str(), device_name.c_str())))) {
                        matched_id = device_ids[i];
                    }
                }
            }
        }

        if (!matched_id) {
            console::printf("dsync/wpd: Device \"%s\" not found among %u devices",
                wide_to_utf8(device_name).c_str(), (unsigned)count);
            for (DWORD i = 0; i < count; i++) CoTaskMemFree(device_ids[i]);
            mgr->Release();
            return false;
        }

        // --- Open the device ---
        IPortableDeviceValues* client_info = nullptr;
        hr = CoCreateInstance(CLSID_PortableDeviceValues, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(&client_info));
        if (SUCCEEDED(hr) && client_info) {
            client_info->SetStringValue(WPD_CLIENT_NAME, L"fb2k dsync");
            client_info->SetUnsignedIntegerValue(WPD_CLIENT_MAJOR_VERSION, 1);
            client_info->SetUnsignedIntegerValue(WPD_CLIENT_MINOR_VERSION, 0);
            client_info->SetUnsignedIntegerValue(WPD_CLIENT_REVISION, 0);
            client_info->SetUnsignedIntegerValue(WPD_CLIENT_DESIRED_ACCESS, GENERIC_READ | GENERIC_WRITE);
        }

        hr = CoCreateInstance(CLSID_PortableDevice, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(&m_device));
        if (FAILED(hr) || !m_device) {
            console::printf("dsync/wpd: Failed to create PortableDevice: 0x%08X", (unsigned)hr);
            if (client_info) client_info->Release();
            for (DWORD i = 0; i < count; i++) CoTaskMemFree(device_ids[i]);
            mgr->Release();
            return false;
        }

        hr = m_device->Open(matched_id, client_info);
        if (client_info) client_info->Release();
        for (DWORD i = 0; i < count; i++) CoTaskMemFree(device_ids[i]);
        mgr->Release();

        if (FAILED(hr)) {
            console::printf("dsync/wpd: Failed to open device: 0x%08X", (unsigned)hr);
            m_device->Release(); m_device = nullptr;
            return false;
        }

        // Get content and properties interfaces
        hr = m_device->Content(&m_content);
        if (FAILED(hr) || !m_content) {
            console::printf("dsync/wpd: Failed to get Content: 0x%08X", (unsigned)hr);
            close();
            return false;
        }

        hr = m_content->Properties(&m_properties);
        if (FAILED(hr) || !m_properties) {
            console::printf("dsync/wpd: Failed to get Properties: 0x%08X", (unsigned)hr);
            close();
            return false;
        }

        console::printf("dsync/wpd: Opened device \"%s\"", wide_to_utf8(device_name).c_str());
        return true;
    }

    void WpdDevice::close() {
        m_nav_cache.clear();
        if (m_properties) { m_properties->Release(); m_properties = nullptr; }
        if (m_content)    { m_content->Release();    m_content    = nullptr; }
        if (m_device)     { m_device->Close(); m_device->Release(); m_device = nullptr; }
        if (m_com_initialized) { CoUninitialize(); m_com_initialized = false; }
    }

    // -----------------------------------------------------------------------
    // Object properties
    // -----------------------------------------------------------------------

    std::wstring WpdDevice::get_object_name(const std::wstring& object_id) {
        if (!m_properties) return {};

        IPortableDeviceKeyCollection* keys = nullptr;
        HRESULT hr = CoCreateInstance(CLSID_PortableDeviceKeyCollection, nullptr,
                                      CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&keys));
        if (FAILED(hr) || !keys) return {};

        keys->Add(WPD_OBJECT_ORIGINAL_FILE_NAME);
        keys->Add(WPD_OBJECT_NAME);

        IPortableDeviceValues* values = nullptr;
        hr = m_properties->GetValues(object_id.c_str(), keys, &values);
        keys->Release();
        if (FAILED(hr) || !values) return {};

        std::wstring result;
        LPWSTR name = nullptr;
        // Prefer ORIGINAL_FILE_NAME (preserves casing), fall back to NAME
        hr = values->GetStringValue(WPD_OBJECT_ORIGINAL_FILE_NAME, &name);
        if (FAILED(hr) || !name)
            hr = values->GetStringValue(WPD_OBJECT_NAME, &name);
        if (SUCCEEDED(hr) && name) {
            result = name;
            CoTaskMemFree(name);
        }
        values->Release();
        return result;
    }

    bool WpdDevice::is_folder_type(const std::wstring& object_id) {
        if (!m_properties) return false;

        IPortableDeviceKeyCollection* keys = nullptr;
        HRESULT hr = CoCreateInstance(CLSID_PortableDeviceKeyCollection, nullptr,
                                      CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&keys));
        if (FAILED(hr) || !keys) return false;
        keys->Add(WPD_OBJECT_CONTENT_TYPE);

        IPortableDeviceValues* values = nullptr;
        hr = m_properties->GetValues(object_id.c_str(), keys, &values);
        keys->Release();
        if (FAILED(hr) || !values) return false;

        GUID ct = GUID_NULL;
        values->GetGuidValue(WPD_OBJECT_CONTENT_TYPE, &ct);
        values->Release();

        return (ct == WPD_CONTENT_TYPE_FOLDER || ct == WPD_CONTENT_TYPE_FUNCTIONAL_OBJECT);
    }

    // -----------------------------------------------------------------------
    // Navigation
    // -----------------------------------------------------------------------

    std::wstring WpdDevice::find_child(const std::wstring& parent_id, const std::wstring& name) {
        if (!m_content) return {};

        ULONGLONG t0 = GetTickCount64();
        IEnumPortableDeviceObjectIDs* enum_obj = nullptr;
        HRESULT hr = m_content->EnumObjects(0, parent_id.c_str(), nullptr, &enum_obj);
        if (FAILED(hr) || !enum_obj) return {};

        std::wstring result;
        LPWSTR ids[32];
        DWORD fetched = 0;
        int scanned = 0;

        while (result.empty()) {
            hr = enum_obj->Next(32, ids, &fetched);
            if (fetched == 0) break;
            for (DWORD i = 0; i < fetched; i++) {
                if (result.empty()) {
                    std::wstring child_name = get_object_name(ids[i]);
                    if (_wcsicmp(child_name.c_str(), name.c_str()) == 0)
                        result = ids[i];
                }
                CoTaskMemFree(ids[i]);
            }
            scanned += (int)fetched;
            if (hr != S_OK) break;
        }
        enum_obj->Release();

        ULONGLONG elapsed = GetTickCount64() - t0;
        if (elapsed > 500) {
            console::printf("dsync/wpd: [tid=%u] find_child \"%s\" scanned %d items in %llums",
                GetCurrentThreadId(), wide_to_utf8(name).c_str(), scanned, elapsed);
        }
        return result;
    }

    std::wstring WpdDevice::navigate(const std::vector<std::wstring>& path, bool create_folders) {
        std::wstring current = WPD_DEVICE_OBJECT_ID;
        std::wstring partial_key;

        for (const auto& component : path) {
            partial_key += L"/";
            partial_key += component;

            // Check navigation cache
            auto cached = m_nav_cache.find(partial_key);
            if (cached != m_nav_cache.end()) {
                current = cached->second;
                continue;
            }

            std::wstring child = find_child(current, component);
            if (child.empty()) {
                if (!create_folders) return {};

                // Create folder
                IPortableDeviceValues* props = nullptr;
                HRESULT hr = CoCreateInstance(CLSID_PortableDeviceValues, nullptr,
                                              CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&props));
                if (FAILED(hr) || !props) return {};

                props->SetStringValue(WPD_OBJECT_PARENT_ID, current.c_str());
                props->SetStringValue(WPD_OBJECT_NAME, component.c_str());
                props->SetStringValue(WPD_OBJECT_ORIGINAL_FILE_NAME, component.c_str());
                props->SetGuidValue(WPD_OBJECT_CONTENT_TYPE, WPD_CONTENT_TYPE_FOLDER);

                LPWSTR new_id = nullptr;
                hr = m_content->CreateObjectWithPropertiesOnly(props, &new_id);
                props->Release();

                if (FAILED(hr) || !new_id) {
                    console::printf("dsync/wpd: Failed to create folder \"%s\": 0x%08X",
                        wide_to_utf8(component).c_str(), (unsigned)hr);
                    return {};
                }
                current = new_id;
                CoTaskMemFree(new_id);
                console::printf("dsync/wpd: Created folder: %s", wide_to_utf8(component).c_str());
            } else {
                current = child;
            }
            m_nav_cache[partial_key] = current;
        }
        return current;
    }

    // -----------------------------------------------------------------------
    // File transfer
    // -----------------------------------------------------------------------

    bool WpdDevice::copy_file_to(const std::wstring& folder_object_id,
                                  const std::wstring& local_path,
                                  const std::wstring& dest_filename) {
        if (!m_content) return false;

        DWORD tid = GetCurrentThreadId();
        ULONGLONG t0 = GetTickCount64();
        std::string dest_u8 = wide_to_utf8(dest_filename);
        console::printf("dsync/wpd: [tid=%u] copy_file_to start: %s", tid, dest_u8.c_str());

        // Open local file
        HANDLE hFile = CreateFileW(local_path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                    nullptr, OPEN_EXISTING, 0, nullptr);
        if (hFile == INVALID_HANDLE_VALUE) {
            console::printf("dsync/wpd: [tid=%u] Cannot open local file: %s",
                tid, wide_to_utf8(local_path).c_str());
            return false;
        }
        LARGE_INTEGER file_size;
        GetFileSizeEx(hFile, &file_size);
        console::printf("dsync/wpd: [tid=%u] local file size: %lld bytes", tid, file_size.QuadPart);

        // Delete existing file with same name
        console::printf("dsync/wpd: [tid=%u] find_child (check existing)...", tid);
        ULONGLONG t_fc = GetTickCount64();
        std::wstring existing = find_child(folder_object_id, dest_filename);
        console::printf("dsync/wpd: [tid=%u] find_child done (+%llums)", tid, GetTickCount64() - t_fc);
        if (!existing.empty()) {
            console::printf("dsync/wpd: [tid=%u] deleting existing object...", tid);
            ULONGLONG t_del = GetTickCount64();
            delete_object(existing);
            console::printf("dsync/wpd: [tid=%u] delete done (+%llums)", tid, GetTickCount64() - t_del);
        }

        // Create object on device
        IPortableDeviceValues* props = nullptr;
        HRESULT hr = CoCreateInstance(CLSID_PortableDeviceValues, nullptr,
                                      CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&props));
        if (FAILED(hr) || !props) { CloseHandle(hFile); return false; }

        props->SetStringValue(WPD_OBJECT_PARENT_ID, folder_object_id.c_str());
        props->SetStringValue(WPD_OBJECT_NAME, dest_filename.c_str());
        props->SetStringValue(WPD_OBJECT_ORIGINAL_FILE_NAME, dest_filename.c_str());
        props->SetUnsignedLargeIntegerValue(WPD_OBJECT_SIZE, (ULONGLONG)file_size.QuadPart);
        props->SetGuidValue(WPD_OBJECT_CONTENT_TYPE, WPD_CONTENT_TYPE_GENERIC_FILE);
        props->SetGuidValue(WPD_OBJECT_FORMAT, WPD_OBJECT_FORMAT_UNSPECIFIED);

        console::printf("dsync/wpd: [tid=%u] CreateObjectWithPropertiesAndData...", tid);
        ULONGLONG t_create = GetTickCount64();
        IStream* stream = nullptr;
        DWORD optimal_buf = 0;
        hr = m_content->CreateObjectWithPropertiesAndData(props, &stream, &optimal_buf, nullptr);
        props->Release();
        console::printf("dsync/wpd: [tid=%u] CreateObjectWithPropertiesAndData done (+%llums) hr=0x%08X buf=%u",
            tid, GetTickCount64() - t_create, (unsigned)hr, (unsigned)optimal_buf);

        if (FAILED(hr) || !stream) {
            console::printf("dsync/wpd: [tid=%u] CreateObjectWithPropertiesAndData failed: 0x%08X", tid, (unsigned)hr);
            CloseHandle(hFile);
            return false;
        }

        // Stream data
        if (optimal_buf == 0 || optimal_buf > 1024 * 1024) optimal_buf = 256 * 1024;
        std::vector<BYTE> buf(optimal_buf);
        bool ok = true;
        DWORD bytes_read = 0;
        ULONGLONG total_written = 0;
        int chunk_idx = 0;

        console::printf("dsync/wpd: [tid=%u] streaming data (chunk_size=%u)...", tid, optimal_buf);
        ULONGLONG t_stream = GetTickCount64();

        while (ReadFile(hFile, buf.data(), optimal_buf, &bytes_read, nullptr) && bytes_read > 0) {
            ULONGLONG t_chunk = GetTickCount64();
            ULONG written = 0;
            hr = stream->Write(buf.data(), bytes_read, &written);
            ULONGLONG chunk_ms = GetTickCount64() - t_chunk;
            if (chunk_ms > 2000) {
                // Warn if a single chunk write took more than 2 seconds
                console::printf("dsync/wpd: [tid=%u] SLOW chunk #%d: %llums (%u bytes)",
                    tid, chunk_idx, chunk_ms, bytes_read);
            }
            if (FAILED(hr)) {
                console::printf("dsync/wpd: [tid=%u] Stream write error at chunk #%d: 0x%08X",
                    tid, chunk_idx, (unsigned)hr);
                ok = false;
                break;
            }
            total_written += written;
            chunk_idx++;
        }
        CloseHandle(hFile);
        console::printf("dsync/wpd: [tid=%u] streaming done (+%llums, %d chunks, %llu bytes written)",
            tid, GetTickCount64() - t_stream, chunk_idx, total_written);

        if (ok) {
            console::printf("dsync/wpd: [tid=%u] Commit...", tid);
            ULONGLONG t_commit = GetTickCount64();
            hr = stream->Commit(STGC_DEFAULT);
            console::printf("dsync/wpd: [tid=%u] Commit done (+%llums) hr=0x%08X",
                tid, GetTickCount64() - t_commit, (unsigned)hr);
            if (FAILED(hr)) {
                console::printf("dsync/wpd: [tid=%u] Stream commit error: 0x%08X", tid, (unsigned)hr);
                ok = false;
            }
        }
        stream->Release();

        console::printf("dsync/wpd: [tid=%u] copy_file_to %s: %s (%lldms total)",
            tid, ok ? "OK" : "FAILED", dest_u8.c_str(), (long long)(GetTickCount64() - t0));
        return ok;
    }

    bool WpdDevice::copy_file_from(const std::wstring& file_object_id,
                                    const std::wstring& local_path) {
        if (!m_content) return false;

        IPortableDeviceResources* resources = nullptr;
        HRESULT hr = m_content->Transfer(&resources);
        if (FAILED(hr) || !resources) return false;

        IStream* stream = nullptr;
        DWORD optimal_buf = 0;
        hr = resources->GetStream(file_object_id.c_str(), WPD_RESOURCE_DEFAULT, STGM_READ,
                                   &optimal_buf, &stream);
        if (FAILED(hr) || !stream) {
            console::printf("dsync/wpd: GetStream failed: 0x%08X", (unsigned)hr);
            resources->Release();
            return false;
        }

        HANDLE hFile = CreateFileW(local_path.c_str(), GENERIC_WRITE, 0, nullptr,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile == INVALID_HANDLE_VALUE) {
            stream->Release();
            resources->Release();
            return false;
        }

        if (optimal_buf == 0 || optimal_buf > 1024 * 1024) optimal_buf = 256 * 1024;
        std::vector<BYTE> buf(optimal_buf);
        bool ok = true;

        while (true) {
            ULONG bytes_read = 0;
            hr = stream->Read(buf.data(), optimal_buf, &bytes_read);
            if (bytes_read == 0) break;
            DWORD written = 0;
            if (!WriteFile(hFile, buf.data(), bytes_read, &written, nullptr)) {
                ok = false;
                break;
            }
            if (hr != S_OK) break; // S_FALSE = end of data
        }

        CloseHandle(hFile);
        stream->Release();
        resources->Release();
        return ok;
    }

    // -----------------------------------------------------------------------
    // Directory listing & deletion
    // -----------------------------------------------------------------------

    std::vector<WpdDevice::DirEntry> WpdDevice::list_children(const std::wstring& folder_id) {
        std::vector<DirEntry> result;
        if (!m_content) return result;

        IEnumPortableDeviceObjectIDs* enum_obj = nullptr;
        HRESULT hr = m_content->EnumObjects(0, folder_id.c_str(), nullptr, &enum_obj);
        if (FAILED(hr) || !enum_obj) return result;

        LPWSTR ids[32];
        DWORD fetched = 0;

        while (true) {
            hr = enum_obj->Next(32, ids, &fetched);
            if (fetched == 0) break;
            for (DWORD i = 0; i < fetched; i++) {
                DirEntry entry;
                entry.object_id = ids[i];
                entry.name = get_object_name(ids[i]);
                entry.is_folder = is_folder_type(ids[i]);
                result.push_back(std::move(entry));
                CoTaskMemFree(ids[i]);
            }
            if (hr != S_OK) break;
        }
        enum_obj->Release();
        return result;
    }

    bool WpdDevice::delete_object(const std::wstring& object_id) {
        if (!m_content) return false;

        IPortableDevicePropVariantCollection* to_delete = nullptr;
        HRESULT hr = CoCreateInstance(CLSID_PortableDevicePropVariantCollection, nullptr,
                                      CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&to_delete));
        if (FAILED(hr) || !to_delete) return false;

        // Allocate a CoTaskMem copy for the PROPVARIANT
        PROPVARIANT pv;
        PropVariantInit(&pv);
        pv.vt = VT_LPWSTR;
        pv.pwszVal = (LPWSTR)CoTaskMemAlloc((object_id.size() + 1) * sizeof(WCHAR));
        if (pv.pwszVal)
            wmemcpy(pv.pwszVal, object_id.c_str(), object_id.size() + 1);
        to_delete->Add(&pv);
        PropVariantClear(&pv);

        hr = m_content->Delete(PORTABLE_DEVICE_DELETE_NO_RECURSION, to_delete, nullptr);
        to_delete->Release();
        return SUCCEEDED(hr);
    }

    void WpdDevice::scan_recursive(const std::wstring& folder_id,
                                    const std::wstring& base_path,
                                    const std::function<void(const std::wstring&, const std::string&, bool)>& cb) {
        auto children = list_children(folder_id);
        for (const auto& child : children) {
            std::wstring child_path = base_path.empty()
                ? child.name
                : (base_path + L"\\" + child.name);
            std::string utf8_path = wide_to_utf8(child_path);
            cb(child.object_id, utf8_path, child.is_folder);
            if (child.is_folder)
                scan_recursive(child.object_id, child_path, cb);
        }
    }

} // namespace dsync
