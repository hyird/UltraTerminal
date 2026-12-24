#pragma once
#include <filesystem>
#include <memory>

#include <ruvia/event_loop_ref.h>
#include <ruvia/stop_token.h>
#include <ruvia/task.h>

#include "features/connection/connection.config.h"
#include "ultraterimal/protocol/message.protocol.h"

namespace ultraterimal::agent {
ruvia::task<void> prepareAgentUpdate(ruvia::event_loop_ref loop, const ConnectionConfig& config, const std::filesystem::path& executable, std::shared_ptr<const wire::Envelope> command, ruvia::stop_token stop);
int runAgentUpdate();
} // namespace ultraterimal::agent
