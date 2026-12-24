#pragma once
#include <deque>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>

#include <ruvia/event_loop_ref.h>
#include <ruvia/stop_token.h>
#include <ruvia/task.h>
#include <ruvia/worker_signal.h>

#include "features/connection/connection.config.h"
#include "features/connection/control_queue.runtime.h"
#include "features/logging/log.runtime.h"

namespace ultraterimal::agent {
// One serialized mailbox per control connection. The durable journal outlives
// the connection, including the service restart performed by the installer.
class UpdateDelivery {
  public:
    UpdateDelivery(ruvia::event_loop_ref loop, const std::filesystem::path& executable, const ConnectionConfig& config, ControlSendQueue& replies, AgentLogBuffer& logs)
        : loop_(std::move(loop)), wake_(loop_.worker()), executable_(executable), config_(config), replies_(replies), logs_(logs) {}
    void receive(wire::Envelope message);
    void cancel() {
        stop_.request_stop();
        wake_.notify();
    }
    ruvia::task<void> run();

  private:
    ruvia::event_loop_ref loop_;
    ruvia::worker_signal wake_;
    ruvia::stop_source stop_;
    const std::filesystem::path& executable_;
    const ConnectionConfig& config_;
    ControlSendQueue& replies_;
    AgentLogBuffer& logs_;
    std::deque<std::shared_ptr<const wire::Envelope>> inbox_;
    std::unordered_set<std::string> sent_;
};
} // namespace ultraterimal::agent
