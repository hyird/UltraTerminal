#include "server.runtime.h"

#include <stdexcept>

#include <ruvia/app.h>

namespace ultraterimal::server {
void ServerSharedState::bindWorkers() {
    // Called by the application startup hook, never a Worker. No listener
    // admits requests until the directory is fully populated and immutable.
    const auto workers = ruvia::app().worker_refs();
    if (workers.empty()) {
        throw std::runtime_error("No Web workers available");
    }
    owners_.reserve(workers.size());
    for (const auto& worker : workers) {
        ConnectionOwner owner;
        auto submitted = worker.submit([&owner](ruvia::web_worker_context& context) -> ruvia::task<void> {
            owner = {context.worker(), context.worker_state<ServerRuntime>().live};
            co_return;
        });
        if (!submitted.accepted()) {
            throw std::runtime_error("Cannot bind Web worker cleanup lane");
        }
        std::move(submitted).take_value().take_value();
        owners_.emplace(worker.id(), std::move(owner));
    }
}
} // namespace ultraterimal::server
