#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>

namespace ultraterimal::server {
struct DeviceOnlineState {
    bool online = false;
    std::string agentVersion;
    std::string platform;
    bool captureAvailable = false;
    bool terminalAvailable = false;
    bool windowsLoginAvailable = false;
    bool execCommandAvailable = false;
    bool desktopAutomationAvailable = false;
    bool fileTransferAvailable = false;
    bool agentUpdateAvailable = false;
};
using DeviceOnlineStates = std::unordered_map<std::string, DeviceOnlineState>;
struct DeviceSessionCapabilities {
    bool inputSupported = false;
    bool requestedSupported = false;
};
struct DeviceRestartCapability {
    bool ready = false;
    std::uint64_t bootTimeUnixSeconds = 0;
};
} // namespace ultraterimal::server
