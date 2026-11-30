#include "features/mcp/snapshot.runtime.h"

#include "modules/identity/identity.service.h"

namespace ultraterimal::server {
std::shared_ptr<DesktopSnapshotWaiter> DesktopSnapshotHub::create(const std::string& deviceId, ruvia::worker_ref httpWorker) {
    std::lock_guard lock(mutex_);
    if (pending_.size() >= 16) {
        return nullptr;
    }
    std::string id = randomToken();
    auto waiter = std::make_shared<DesktopSnapshotWaiter>(id, deviceId, std::move(httpWorker));
    pending_.emplace(std::move(id), waiter);
    return waiter;
}

bool DesktopSnapshotHub::complete(const std::string& deviceId, wire::DesktopSnapshotResult result) {
    std::shared_ptr<DesktopSnapshotWaiter> waiter;
    {
        std::lock_guard lock(mutex_);
        const auto it = pending_.find(result.snapshot_id());
        if (it == pending_.end() || it->second->deviceId != deviceId) {
            return false;
        }
        waiter = it->second;
        pending_.erase(it);
    }
    waiter->finish(std::move(result));
    return true;
}

void DesktopSnapshotHub::remove(const std::string& snapshotId) {
    std::shared_ptr<DesktopSnapshotWaiter> waiter;
    {
        std::lock_guard lock(mutex_);
        if (const auto it = pending_.find(snapshotId); it != pending_.end()) {
            waiter = std::move(it->second);
            pending_.erase(it);
        }
    }
    if (waiter) {
        waiter->cancel();
    }
}
} // namespace ultraterimal::server
