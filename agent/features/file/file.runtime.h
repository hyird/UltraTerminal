#pragma once
#include <asio/awaitable.hpp>

#include <ruvia/event_loop.h>
#include <ruvia/stop_token.h>

#include "features/connection/connection.config.h"
#include "ultraterimal/protocol/file.protocol.h"

namespace ultraterimal::agent {
asio::awaitable<void> runFileTransfer(ruvia::event_loop loop, ConnectionConfig config, wire::FileTransferStart request, ruvia::stop_token cancelToken = {});
} // namespace ultraterimal::agent
