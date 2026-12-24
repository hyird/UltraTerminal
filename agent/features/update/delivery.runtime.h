#pragma once
#include <deque>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_set>

#include <ruvia/task.h>
#include <ruvia/worker_signal.h>

#include "features/connection/control_queue.runtime.h"
#include "features/logging/log.runtime.h"

namespace ultraterimal::agent {
// One serialized mailbox per control connection. The durable journal outlives
// the connection, including the service restart performed by the installer.
class UpdateDelivery {
  public:
    UpdateDelivery(const ruvia::worker_ref& worker, const std::filesystem::path& executable, ControlSendQueue& replies, AgentLogBuffer& logs)
        : wake_(worker), executable_(executable), replies_(replies), logs_(logs) {}
    void receive(wire::Envelope message);
    void cancel() { wake_.notify(); }
    ruvia::task<void> run();

  private:
    ruvia::worker_signal wake_;
    const std::filesystem::path& executable_;
    ControlSendQueue& replies_;
    AgentLogBuffer& logs_;
    std::deque<std::shared_ptr<const wire::Envelope>> inbox_;
    std::unordered_set<std::string> sent_;
};
} // namespace ultraterimal::agent
