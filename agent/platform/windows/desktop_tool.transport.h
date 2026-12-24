#pragma once
#include <asio/awaitable.hpp>
#include <cstdint>

#include <ruvia/event_loop_ref.h>

#include "ultraterimal/protocol/automation.protocol.h"

namespace ultraterimal::agent {
class NamedPipeTransport;

wire::DesktopSnapshotResult executeDesktopSnapshot(const wire::DesktopSnapshotStart& request);
wire::DesktopActionResult executeDesktopAction(const wire::DesktopActionRequest& request);
asio::awaitable<std::uint32_t> runDesktopToolWorker(ruvia::event_loop_ref loop, NamedPipeTransport& pipe);
} // namespace ultraterimal::agent
