#pragma once
#include <string>
#include <vector>
#include <map>
#include <functional>

// Forward declarations for WPD COM interfaces
struct IPortableDevice;
struct IPortableDeviceContent;
struct IPortableDeviceProperties;

namespace dsync {

struct WpdPath {
    std::wstring device_name;             // e.g. L"Pixel 5"
    std::vector<std::wstring> components; // e.g. [L"Internal shared storage", L"Music"]
};

bool is_wpd_path(const char* path);
bool parse_wpd_path(const char* path, WpdPath& out);
std::wstring utf8_to_wide(const std::string& utf8);
std::string  wide_to_utf8(const std::wstring& wide);

class WpdDevice {
public:
    WpdDevice();
    ~WpdDevice();

    // Open device by friendly name (e.g. L"Pixel 5")
    bool open(const std::wstring& device_name);
    void close();
    bool is_open() const { return m_device != nullptr; }

    // Navigate from device root through path components.
    // Returns the WPD object ID of the final element.
    // If create_folders is true, missing folders are created.
    std::wstring navigate(const std::vector<std::wstring>& path, bool create_folders = false);

    // Copy a local file to a folder on the device.
    bool copy_file_to(const std::wstring& folder_object_id,
                      const std::wstring& local_path,
                      const std::wstring& dest_filename);

    // Download a file from device to a local path.
    bool copy_file_from(const std::wstring& file_object_id,
                        const std::wstring& local_path);

    // Find a child object by name under a parent.
    std::wstring find_child(const std::wstring& parent_id, const std::wstring& name);

    struct DirEntry {
        std::wstring object_id;
        std::wstring name;
        bool is_folder;
    };
    std::vector<DirEntry> list_children(const std::wstring& folder_id);

    bool delete_object(const std::wstring& object_id);

    // Recursive scan. Callback receives (object_id, relative_path_utf8, is_folder).
    void scan_recursive(const std::wstring& folder_id,
                        const std::wstring& base_path,
                        const std::function<void(const std::wstring&, const std::string&, bool)>& cb);

private:
    IPortableDevice*           m_device     = nullptr;
    IPortableDeviceContent*    m_content    = nullptr;
    IPortableDeviceProperties* m_properties = nullptr;

    // Navigation cache: path_key -> object_id
    std::map<std::wstring, std::wstring> m_nav_cache;
    bool m_com_initialized = false;  // true if we called CoInitializeEx

    std::wstring get_object_name(const std::wstring& object_id);
    bool is_folder_type(const std::wstring& object_id);
};

} // namespace dsync
