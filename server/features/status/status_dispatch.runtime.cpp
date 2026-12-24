#include "status_dispatch.runtime.h"

#include <ruvia/app.h>

#include "config/server.runtime.h"

namespace ultraterimal::server {
void publishClusterStatus(ServerRuntime& local, const std::string& event) {
    auto& broadcast = local.shared->statusBroadcast;
    if (broadcast.subscribers.load(std::memory_order_acquire) == 0) {
        return;
    }
    local.status.publish(event);
    for (const auto& worker : ruvia::app().worker_refs()) {
        if (worker.is_current()) {
            continue;
        }
        const auto posted = worker.post([event](ruvia::web_worker_context& context) -> ruvia::task<void> {
            context.worker_state<ServerRuntime>().status.publish(event);
            co_return;
        });
        if (!posted.accepted()) {
            // Later events cannot repair an arbitrary lost invalidation. Even an
            // otherwise idle subscriber must rebuild from a new snapshot.
            broadcast.epoch.fetch_add(1, std::memory_order_release);
        }
    }
}
} // namespace ultraterimal::server
