#pragma once
#include <asio/awaitable.hpp>
#include <optional>

#include <ruvia/event_loop_ref.h>
#include <ruvia/stop_token.h>

#include "features/connection/connection.config.h"
#include "ultraterimal/protocol/file.protocol.h"

namespace ultraterimal::agent {
// Only setup failures before FileTransferHello are reported on the control stream.
asio::awaitable<std::optional<wire::FileTransferRejected::Reason>> runFileTransfer(ruvia::event_loop_ref loop, ConnectionConfig config, wire::FileTransferStart request, ruvia::stop_token cancelToken);
} // namespace ultraterimal::agent
