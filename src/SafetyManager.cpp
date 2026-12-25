#include "SafetyManager.h"
#include <vector>
#include <iostream>

namespace RemoteControl {

SafetyManager::SafetyManager()
    : m_isEmergencyStopped(false) {
}

SafetyManager::~SafetyManager() {
    ReleaseAll();
}

void SafetyManager::RegisterKeyDown(WORD vk, WORD scanCode, DWORD flags) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_heldKeys[vk] = { scanCode, flags };
    m_lastPressMs[vk] = GetTickCount64();
}

bool SafetyManager::WasPressedByUs(WORD vk) const {
    static constexpr ULONGLONG RecentPressMs = 500;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_heldKeys.count(vk) > 0) {
        return true;
    }
    auto it = m_lastPressMs.find(vk);
    return it != m_lastPressMs.end() && GetTickCount64() - it->second < RecentPressMs;
}

void SafetyManager::RegisterKeyUp(WORD vk) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_heldKeys.erase(vk);
}

void SafetyManager::RegisterMouseDown(int button) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_heldMouseButtons.insert(button);
}

void SafetyManager::RegisterMouseUp(int button) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_heldMouseButtons.erase(button);
}

void SafetyManager::ReleaseAll() {
    std::lock_guard<std::mutex> lock(m_mutex);

    std::vector<INPUT> inputs;

    // Release all held mouse buttons
    for (int button : m_heldMouseButtons) {
        INPUT input = {};
        input.type = INPUT_MOUSE;

        if (button == 1) { // Left
            input.mi.dwFlags = MOUSEEVENTF_LEFTUP;
            inputs.push_back(input);
        } else if (button == 2) { // Right
            input.mi.dwFlags = MOUSEEVENTF_RIGHTUP;
            inputs.push_back(input);
        } else if (button == 3) { // Middle
            input.mi.dwFlags = MOUSEEVENTF_MIDDLEUP;
            inputs.push_back(input);
        } else if (button == 4 || button == 5) { // Back / Forward
            input.mi.dwFlags = MOUSEEVENTF_XUP;
            input.mi.mouseData = button == 4 ? XBUTTON1 : XBUTTON2;
            inputs.push_back(input);
        }
    }
    m_heldMouseButtons.clear();

    // Release all held keyboard keys
    for (const auto& held : m_heldKeys) {
        INPUT input = {};
        input.type = INPUT_KEYBOARD;
        input.ki.wVk = held.first;
        input.ki.wScan = held.second.scanCode;
        input.ki.dwFlags = held.second.flags | KEYEVENTF_KEYUP;
        inputs.push_back(input);
    }
    m_heldKeys.clear();

    if (!inputs.empty()) {
        UINT sent = SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
        (void)sent;
    }
}

void SafetyManager::TriggerEmergencyStop() {
    m_isEmergencyStopped.store(true);
    ReleaseAll();
    std::cout << "[SAFETY] Emergency stop triggered! All inputs released and locked." << std::endl;
}

void SafetyManager::ResetEmergencyStop() {
    m_isEmergencyStopped.store(false);
    std::cout << "[SAFETY] Emergency stop reset. Input accepted." << std::endl;
}

bool SafetyManager::IsEmergencyStopped() const {
    return m_isEmergencyStopped.load();
}

size_t SafetyManager::GetHeldKeyCount() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_heldKeys.size();
}

size_t SafetyManager::GetHeldButtonCount() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_heldMouseButtons.size();
}

} // namespace RemoteControl
