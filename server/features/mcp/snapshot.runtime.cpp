#include "features/mcp/snapshot.runtime.h"

#include <stdexcept>

#include "features/desktop/desktop.runtime.h"
#include "modules/identity/identity.service.h"

namespace ultraterimal::server {
DesktopSnapshotWaiter::~DesktopSnapshotWaiter() {
    if (reserved_) {
        budget_->release(reserved_);
    }
}

void DesktopSnapshotWaiter::finish(wire::DesktopSnapshotResult response) {
    // The native reader accounts for its own wire buffer. Retain the PNG and
    // its Base64 expansion against the shared desktop budget through encoding.
    const auto bytes = response.png_data().size();
    if (bytes) {
        const auto cost = bytes + 4 * ((bytes + 2) / 3);
        if (budget_->tryReserve(cost)) {
            reserved_ = cost;
        } else {
            wire::DesktopSnapshotResult busy;
            busy.set_snapshot_id(snapshotId);
            busy.set_error(wire::DESKTOP_TOOL_ERROR_BUSY);
            response.Swap(&busy);
        }
    }
    (void)result.reply().complete(std::move(response));
}

std::shared_ptr<DesktopSnapshotWaiter> DesktopSnapshotHub::create(const std::string& deviceId, ruvia::worker_ref httpWorker) {
    auto waiter = std::make_shared<DesktopSnapshotWaiter>(randomToken(), deviceId, std::move(httpWorker), budget_);
    std::lock_guard lock(mutex_);
    if (!pending_.emplace(waiter->snapshotId, waiter).second) {
        throw std::runtime_error("Duplicate desktop snapshot identifier");
    }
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
        waiter = std::move(it->second);
        pending_.erase(it);
    }
    waiter->finish(std::move(result));
    return true;
}

void DesktopSnapshotHub::cancel(DesktopSnapshotWaiter& waiter) {
    {
        std::lock_guard lock(mutex_);
        pending_.erase(waiter.snapshotId);
    }
    waiter.result.close();
}
} // namespace ultraterimal::server
