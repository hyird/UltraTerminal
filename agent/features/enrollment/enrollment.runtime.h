#pragma once
#include <string>
#include <string_view>

#include "features/connection/connection.config.h"

namespace ultraterimal::agent {
// One-shot setup runs on the invoking account, never on a running service worker.
ConnectionConfig enrollDevice(ConnectionConfig config, std::string code, std::string name);
ConnectionConfig enrollDeviceFromJson(ConnectionConfig config, std::string_view input);
} // namespace ultraterimal::agent
