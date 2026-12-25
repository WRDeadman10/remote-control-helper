#include "VirtualDisplay.h"
#include <windows.h>
#include <setupapi.h>
#include <newdev.h>
#include <vector>

namespace RemoteControl {

namespace {

constexpr const wchar_t* HardwareId = L"Root\\MttVDD";
constexpr const wchar_t* OwnKey = L"SOFTWARE\\LanCameraRemoteControl";
constexpr const wchar_t* CreatedValue = L"VirtualDisplayCreated";
constexpr const wchar_t* DriverKey = L"SOFTWARE\\MikeTheTech\\VirtualDisplayDriver";
constexpr const wchar_t* DriverPathValue = L"VDDPATH"; // folder in which the driver looks for vdd_settings.xml

// Display adapter class, also used by MttVDD.inf.
constexpr GUID DisplayClass = { 0x4d36e968, 0xe325, 0x11ce, { 0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18 } };

std::string LastErrorText(const char* step) {
    return std::string(step) + " failed (error " + std::to_string(GetLastError()) + ").";
}

// Device information lists stay valid only until they are destroyed.
class DeviceList {
public:
    explicit DeviceList(HDEVINFO handle) : m_handle(handle) {
    }
    ~DeviceList() {
        if (m_handle != INVALID_HANDLE_VALUE) {
            SetupDiDestroyDeviceInfoList(m_handle);
        }
    }
    DeviceList(const DeviceList&) = delete;
    DeviceList& operator=(const DeviceList&) = delete;
    HDEVINFO Get() const { return m_handle; }

private:
    HDEVINFO m_handle;
};

bool HasHardwareId(HDEVINFO list, SP_DEVINFO_DATA& device) {
    wchar_t ids[1024] = {0};
    if (!SetupDiGetDeviceRegistryPropertyW(list, &device, SPDRP_HARDWAREID, nullptr, reinterpret_cast<PBYTE>(ids),
                                           sizeof(ids) - 2 * sizeof(wchar_t), nullptr)) {
        return false;
    }
    for (const wchar_t* id = ids; *id != L'\0'; id += wcslen(id) + 1) {
        if (_wcsicmp(id, HardwareId) == 0) {
            return true;
        }
    }
    return false;
}

std::vector<SP_DEVINFO_DATA> FindDevices(HDEVINFO list) {
    std::vector<SP_DEVINFO_DATA> found;
    SP_DEVINFO_DATA device = {};
    device.cbSize = sizeof(device);
    for (DWORD index = 0; SetupDiEnumDeviceInfo(list, index, &device); ++index) {
        if (HasHardwareId(list, device)) {
            found.push_back(device);
        }
    }
    return found;
}

bool SetMachineValue(const wchar_t* key, const wchar_t* name, DWORD type, const void* data, DWORD size) {
    return RegSetKeyValueW(HKEY_LOCAL_MACHINE, key, name, type, data, size) == ERROR_SUCCESS;
}

bool WasCreatedByUs() {
    DWORD value = 0;
    DWORD size = sizeof(value);
    return RegGetValueW(HKEY_LOCAL_MACHINE, OwnKey, CreatedValue, RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS && value == 1;
}

} // namespace

bool VirtualDisplay::Exists() {
    DeviceList list(SetupDiGetClassDevsW(&DisplayClass, nullptr, nullptr, 0));
    return list.Get() != INVALID_HANDLE_VALUE && !FindDevices(list.Get()).empty();
}

bool VirtualDisplay::Install(const std::wstring& infPath, std::string& outMessage) {
    if (GetFileAttributesW(infPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        outMessage = "The driver file was not found.";
        return false;
    }
    if (Exists()) {
        outMessage = "A virtual display is already installed.";
        return true;
    }

    // Before the device starts, because the driver reads its settings then. A path that is already set belongs to the user.
    const std::wstring folder = infPath.substr(0, infPath.find_last_of(L"\\/"));
    if (RegGetValueW(HKEY_LOCAL_MACHINE, DriverKey, DriverPathValue, RRF_RT_REG_SZ, nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
        SetMachineValue(DriverKey, DriverPathValue, REG_SZ, folder.c_str(), static_cast<DWORD>((folder.size() + 1) * sizeof(wchar_t)));
    }

    DeviceList list(SetupDiCreateDeviceInfoList(&DisplayClass, nullptr));
    if (list.Get() == INVALID_HANDLE_VALUE) {
        outMessage = LastErrorText("Creating the device list");
        return false;
    }
    SP_DEVINFO_DATA device = {};
    device.cbSize = sizeof(device);
    if (!SetupDiCreateDeviceInfoW(list.Get(), L"Display", &DisplayClass, nullptr, nullptr, DICD_GENERATE_ID, &device)) {
        outMessage = LastErrorText("Creating the device");
        return false;
    }
    std::vector<wchar_t> ids(HardwareId, HardwareId + wcslen(HardwareId));
    ids.push_back(L'\0');
    ids.push_back(L'\0'); // a list of strings ends with an empty one
    if (!SetupDiSetDeviceRegistryPropertyW(list.Get(), &device, SPDRP_HARDWAREID, reinterpret_cast<const BYTE*>(ids.data()),
                                           static_cast<DWORD>(ids.size() * sizeof(wchar_t))) ||
        !SetupDiCallClassInstaller(DIF_REGISTERDEVICE, list.Get(), &device)) {
        outMessage = LastErrorText("Registering the device (administrator rights are required)");
        return false;
    }

    BOOL needsRestart = FALSE;
    if (!UpdateDriverForPlugAndPlayDevicesW(nullptr, HardwareId, infPath.c_str(), INSTALLFLAG_FORCE, &needsRestart)) {
        outMessage = LastErrorText("Installing the driver");
        SetupDiCallClassInstaller(DIF_REMOVE, list.Get(), &device); // no driver: do not leave a broken device behind
        return false;
    }
    const DWORD created = 1;
    SetMachineValue(OwnKey, CreatedValue, REG_DWORD, &created, sizeof(created));
    outMessage = needsRestart ? "Virtual display installed. Restart Windows to use it." : "Virtual display installed.";
    return true;
}

bool VirtualDisplay::Remove(std::string& outMessage) {
    if (!WasCreatedByUs()) {
        outMessage = "No virtual display of LAN Camera is installed.";
        return true;
    }
    DeviceList list(SetupDiGetClassDevsW(&DisplayClass, nullptr, nullptr, 0));
    bool isRemoved = list.Get() != INVALID_HANDLE_VALUE;
    if (isRemoved) {
        for (SP_DEVINFO_DATA& device : FindDevices(list.Get())) {
            if (!SetupDiCallClassInstaller(DIF_REMOVE, list.Get(), &device)) {
                outMessage = LastErrorText("Removing the device");
                isRemoved = false;
            }
        }
    }
    if (!isRemoved) {
        return false;
    }
    RegDeleteKeyValueW(HKEY_LOCAL_MACHINE, OwnKey, CreatedValue);
    outMessage = "Virtual display removed.";
    return true;
}

} // namespace RemoteControl
