#pragma once

#include <windows.h>
#include <map>
#include <set>
#include <atomic>
#include <mutex>

namespace RemoteControl {

class SafetyManager {
public:
    SafetyManager();
    ~SafetyManager();

    // scanCode and flags are the ones the key was pressed with: Windows only releases it when they match, for example
    // AltGr and the right Ctrl need KEYEVENTF_EXTENDEDKEY.
    void RegisterKeyDown(WORD vk, WORD scanCode = 0, DWORD flags = 0);
    void RegisterKeyUp(WORD vk);

    void RegisterMouseDown(int button);
    void RegisterMouseUp(int button);

    void ReleaseAll();

    // True while this program holds the key or has just pressed it, so it does not come from the person at the PC.
    bool WasPressedByUs(WORD vk) const;

    void TriggerEmergencyStop();
    void ResetEmergencyStop();
    bool IsEmergencyStopped() const;

    size_t GetHeldKeyCount() const;
    size_t GetHeldButtonCount() const;

private:
    struct HeldKey {
        WORD scanCode;
        DWORD flags;
    };
    std::map<WORD, HeldKey> m_heldKeys;
    std::map<WORD, ULONGLONG> m_lastPressMs;
    std::set<int> m_heldMouseButtons;
    mutable std::mutex m_mutex;
    std::atomic<bool> m_isEmergencyStopped;
};

} // namespace RemoteControl
