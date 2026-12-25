#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include "JsonLite.h"

namespace RemoteControl {

struct NativeStreamConfig {
    std::string serverUrl = "ws://127.0.0.1:7777";
    std::string roomId = "desktop-host";
    std::string pin = "123456";
    std::vector<std::string> iceUrls;
    uint32_t fps = 30;
    uint32_t bitrateBps = 4000000;
    uint32_t outputIndex = 0;
    bool autoStart = false;
    // Proof that the sender page handed its place in the room to this helper; lets the helper replace it without a gap.
    std::string senderToken;
    // PIN that viewers enter to take control. Empty: the access PIN (streams saved by older versions).
    std::string controlPin;
    // Set by "Disconnect RDP (Keep Screen)": when the RDP window is closed later on, the desktop moves to the PC's own
    // screen again instead of being switched off.
    bool keepScreen = false;
};

// Parses %ProgramData%\LanCamera\host-stream.json. Returns false when serverUrl or roomId is missing.
inline bool ParseHostStreamConfig(const std::string& content, NativeStreamConfig& outConfig) {
    std::string url = JsonLite::ExtractString(content, "serverUrl");
    std::string room = JsonLite::ExtractString(content, "roomId");
    std::string pin = JsonLite::ExtractString(content, "pin");
    if (!url.empty()) outConfig.serverUrl = url;
    if (!room.empty()) outConfig.roomId = room;
    if (!pin.empty()) outConfig.pin = pin;
    std::vector<std::string> ice = JsonLite::ExtractStringArray(content, "iceUrls");
    if (!ice.empty()) outConfig.iceUrls = ice;
    outConfig.fps = static_cast<uint32_t>(JsonLite::ExtractInt(content, "fps", 30));
    outConfig.bitrateBps = static_cast<uint32_t>(JsonLite::ExtractInt(content, "bitrateBps", 4000000));
    outConfig.outputIndex = static_cast<uint32_t>(JsonLite::ExtractInt(content, "outputIndex", 0));
    outConfig.autoStart = JsonLite::ExtractBool(content, "autoStart", false);
    outConfig.senderToken = JsonLite::ExtractString(content, "senderToken");
    outConfig.controlPin = JsonLite::ExtractString(content, "controlPin");
    outConfig.keepScreen = JsonLite::ExtractBool(content, "keepScreen", false);
    return !url.empty() && !room.empty();
}

// Fields that require restarting the sender when they change (autoStart is handled separately; the token, the control PIN
// and keepScreen only matter for the next join or RDP close).
inline bool HostStreamConfigsEquivalent(const NativeStreamConfig& a, const NativeStreamConfig& b) {
    return a.serverUrl == b.serverUrl &&
           a.roomId == b.roomId &&
           a.pin == b.pin &&
           a.iceUrls == b.iceUrls &&
           a.fps == b.fps &&
           a.bitrateBps == b.bitrateBps &&
           a.outputIndex == b.outputIndex;
}

} // namespace RemoteControl
