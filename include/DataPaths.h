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

inline bool IsDataDirectoryOverridden() {
    wchar_t overrideDir[MAX_PATH] = {0};
    DWORD overrideLen = GetEnvironmentVariableW(L"LANCAM_DATA_DIR", overrideDir, MAX_PATH);
    return overrideLen > 0 && overrideLen < MAX_PATH;
}

} // namespace RemoteControl
