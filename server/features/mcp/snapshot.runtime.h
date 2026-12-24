#pragma once
#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

#include <ruvia/task.h>

#include "common/mailbox.h"
#include "ultraterimal/protocol/automation.protocol.h"

namespace ultraterimal::server {
struct DesktopBudget;
struct DesktopSnapshotWaiter {
    std::string snapshotId;
    std::string deviceId;
    Mailbox<wire::DesktopSnapshotResult> result;

    DesktopSnapshotWaiter(std::string id, std::string device, ruvia::worker_ref httpWorker, std::shared_ptr<DesktopBudget> budget)
        : snapshotId(std::move(id)), deviceId(std::move(device)), result(std::move(httpWorker)), budget_(std::move(budget)) {}
    ~DesktopSnapshotWaiter();

  private:
    friend class DesktopSnapshotHub;
    void finish(wire::DesktopSnapshotResult response);
    std::shared_ptr<DesktopBudget> budget_;
    std::size_t reserved_ = 0;
};

class DesktopSnapshotHub {
  public:
    explicit DesktopSnapshotHub(std::shared_ptr<DesktopBudget> budget) : budget_(std::move(budget)) {}
    std::shared_ptr<DesktopSnapshotWaiter> create(const std::string& deviceId, ruvia::worker_ref httpWorker);
    bool complete(const std::string& deviceId, wire::DesktopSnapshotResult result);
    void cancel(DesktopSnapshotWaiter& waiter);

  private:
    std::shared_ptr<DesktopBudget> budget_;
    std::mutex mutex_;
    std::unordered_map<std::string, std::shared_ptr<DesktopSnapshotWaiter>> pending_;
};

template <typename Connection>
ruvia::task<void> serveDesktopSnapshot(Connection& socket, DesktopSnapshotHub& hub, const std::string& deviceId) {
    const auto msg = co_await socket.read(std::chrono::seconds(20));
    if (!msg || !msg->is_binary()) {
        co_return;
    }
    auto parsed = protocol::decodeDesktopSnapshotResult(msg->text());
    if (!parsed) {
        co_return;
    }
    (void)hub.complete(deviceId, std::move(*parsed));
}
} // namespace ultraterimal::server
