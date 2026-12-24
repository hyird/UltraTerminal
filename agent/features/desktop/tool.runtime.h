#pragma once
#include <asio/awaitable.hpp>
#include <filesystem>
#include <optional>

#include <ruvia/event_loop_ref.h>
#include <ruvia/stop_token.h>

#include "features/connection/connection.config.h"
#include "ultraterimal/protocol/automation.protocol.h"

namespace ultraterimal::agent {
asio::awaitable<void> runDesktopSnapshot(ruvia::event_loop_ref loop, ConnectionConfig config, std::filesystem::path desktopExecutable, wire::DesktopSnapshotStart request, ruvia::stop_token token, std::optional<wire::DesktopToolErrorCode> immediateError = std::nullopt);
asio::awaitable<wire::DesktopActionResult> runDesktopAction(ruvia::event_loop_ref loop, std::filesystem::path desktopExecutable, wire::DesktopActionRequest request, ruvia::stop_token token);
} // namespace ultraterimal::agent
