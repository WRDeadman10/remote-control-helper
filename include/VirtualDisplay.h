#pragma once

#include <string>

namespace RemoteControl {

// A PC without a monitor has nothing to show once the RDP session moves to its own screen, so nothing can be streamed. The
// installer offers the bundled Virtual Display Driver (MttVDD) for that case. Staging the driver is not enough: it is a
// root device, which exists only when somebody creates it.
class VirtualDisplay {
public:
    static bool Exists();

    // Creates the device unless there is one, and points it to vdd_settings.xml next to the INF. Needs administrator rights.
    static bool Install(const std::wstring& infPath, std::string& outMessage);

    // Removes the device only when Install() created it: the user may have installed the same driver for something else.
    static bool Remove(std::string& outMessage);
};

} // namespace RemoteControl
