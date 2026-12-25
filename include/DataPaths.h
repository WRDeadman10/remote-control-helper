#pragma once

#include <windows.h>
#include <shlobj.h>
#include <string>

namespace RemoteControl {

// Returns the shared state directory (host-stream.json, helper-port.json, RDP transfer broker files).
// Defaults to %ProgramData%\LanCamera; LANCAM_DATA_DIR overrides it for isolated test runs.
inline std::wstring GetDataDirectory() {
    std::wstring dir;
    wchar_t overrideDir[MAX_PATH] = {0};
    DWORD overrideLen = GetEnvironmentVariableW(L"LANCAM_DATA_DIR", overrideDir, MAX_PATH);
    if (overrideLen > 0 && overrideLen < MAX_PATH) {
        dir = overrideDir;
    } else {
        wchar_t progData[MAX_PATH] = {0};
        if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_COMMON_APPDATA, nullptr, 0, progData))) {
            dir = std::wstring(progData) + L"\\LanCamera";
        }
    }
    if (!dir.empty()) {
        CreateDirectoryW(dir.c_str(), nullptr);
    }
    return dir;
}

// Replaces a file in the shared directory. Ordinary users can write there while the service runs as SYSTEM, so an existing
// entry is removed instead of opened: a link put in its place would otherwise be followed with SYSTEM rights.
inline bool WriteFileFresh(const std::wstring& path, const std::string& content) {
    DeleteFileW(path.c_str());
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0;
    const bool ok = WriteFile(file, content.data(), static_cast<DWORD>(content.size()), &written, nullptr) != FALSE &&
                    written == content.size();
    CloseHandle(file);
    return ok;
}

inline bool IsDataDirectoryOverridden() {
    wchar_t overrideDir[MAX_PATH] = {0};
    DWORD overrideLen = GetEnvironmentVariableW(L"LANCAM_DATA_DIR", overrideDir, MAX_PATH);
    return overrideLen > 0 && overrideLen < MAX_PATH;
}

} // namespace RemoteControl
