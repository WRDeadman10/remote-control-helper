#pragma once

#include <windows.h>
#include <string>

namespace RemoteControl {

struct KeyMapping {
    WORD virtualKey;
    bool isExtended;
    bool isValid;
};

// Scan code (set 1) of a key whose character depends on the keyboard layout, 0 for every other key. Sending the position
// instead of a US character lets the layout of this PC decide, as a keyboard plugged into it would: on QWERTZ and AZERTY
// the wrong letters were typed otherwise, and Ctrl+Z became Ctrl+Y.
WORD MapDomCodeToLayoutScanCode(const std::string& domCode);

class KeycodeMapper {
public:
    static KeyMapping MapDomCodeToVirtualKey(const std::string& domCode);
};

} // namespace RemoteControl
