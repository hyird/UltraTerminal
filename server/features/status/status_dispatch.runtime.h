#pragma once

#include <string>

namespace ultraterimal::server {
struct ServerRuntime;
void publishClusterStatus(ServerRuntime& local, const std::string& event);
} // namespace ultraterimal::server
