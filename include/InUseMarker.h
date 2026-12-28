#pragma once

#include <windows.h>

namespace RemoteControl {

// Tells the service that somebody is watching or controlling this PC through one of the helper processes, so that an
// update waits. The marker is a named object that exists as long as a process holds it; it disappears with the process.
class InUseMarker {
public:
    InUseMarker() = default;
    InUseMarker(const InUseMarker&) = delete;
    InUseMarker& operator=(const InUseMarker&) = delete;
    ~InUseMarker() {
        Set(false);
    }

    // Call it again while in use: creating fails while the process of another account holds the marker.
    void Set(bool isInUse) {
        if (isInUse && !m_mutex) {
            m_mutex = CreateMutexW(nullptr, FALSE, Name);
        } else if (!isInUse && m_mutex) {
            CloseHandle(m_mutex);
            m_mutex = nullptr;
        }
    }

    static bool IsSet() {
        HANDLE mutex = OpenMutexW(SYNCHRONIZE, FALSE, Name);
        if (!mutex) {
            return GetLastError() == ERROR_ACCESS_DENIED;
        }
        CloseHandle(mutex);
        return true;
    }

private:
    static constexpr const wchar_t* Name = L"Global\\LanCameraRemoteControl_InUse";
    HANDLE m_mutex = nullptr;
};

} // namespace RemoteControl
