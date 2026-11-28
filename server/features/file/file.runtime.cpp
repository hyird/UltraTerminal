#include "features/file/file.runtime.h"

#include <task_scope.h>

#include "config/server.runtime.h"
#include "modules/identity/identity.service.h"

namespace ultraterimal::server {
std::shared_ptr<FileTransferBridge> FileTransferHub::create(const std::string& deviceId, wire::FileTransferStart::Direction direction, ruvia::worker_ref httpWorker) {
    std::lock_guard lock(mutex_);
    if (activeCount_->load(std::memory_order_relaxed) >= 64) {
        return nullptr;
    }
    std::string id = randomToken();
    auto bridge = std::make_shared<FileTransferBridge>(id, deviceId, direction, std::move(httpWorker));
    pending_.emplace(std::move(id), bridge);
    auto counter = activeCount_;
    activeCount_->fetch_add(1, std::memory_order_relaxed);
    bridge->onRelease = [counter]() noexcept {
        counter->fetch_sub(1, std::memory_order_relaxed);
    };
    return bridge;
}

std::shared_ptr<FileTransferBridge> FileTransferHub::pair(const std::string& transferId, const std::string& deviceId, ruvia::worker_ref agentWorker) {
    std::shared_ptr<FileTransferBridge> bridge;
    {
        std::lock_guard lock(mutex_);
        const auto it = pending_.find(transferId);
        if (it == pending_.end() || it->second->deviceId != deviceId) {
            return nullptr;
        }
        bridge = it->second;
        pending_.erase(it);
    }
    std::optional<ruvia::one_shot_completion<bool>> completion;
    {
        std::lock_guard lock(bridge->mutex);
        if (bridge->closed || bridge->paired) {
            return nullptr;
        }
        bridge->paired = true;
        bridge->toAgent.emplace(ruvia::make_channel<std::string>(std::move(agentWorker), {.capacity_ = 8}));
        completion = std::move(bridge->connectedCompletion);
    }
    if (completion && completion->valid()) {
        (void)completion->complete(true);
    }
    return bridge;
}

void FileTransferHub::remove(const std::string& transferId) {
    std::shared_ptr<FileTransferBridge> bridge;
    {
        std::lock_guard lock(mutex_);
        if (const auto it = pending_.find(transferId); it != pending_.end()) {
            bridge = std::move(it->second);
            pending_.erase(it);
        }
    }
    if (bridge) {
        bridge->close();
    }
}

ruvia::task<FileSessionOpenResult> openFileTransferSession(const ruvia::worker_ref& worker,
                                                           ServerRuntime& runtime,
                                                           const std::string& deviceId,
                                                           wire::FileTransferStart::Direction direction,
                                                           const std::string& path,
                                                           bool overwrite,
                                                           ruvia::stop_token stop,
                                                           std::chrono::seconds metadataTimeout) {
    FileSessionOpenResult out;
    auto bridge = runtime.shared->fileTransfers->create(deviceId, direction, worker);
    if (!bridge) {
        out.status = FileSessionOpenStatus::kTooManyTransfers;
        co_return out;
    }
    FileTransferLease lease(runtime.shared->fileTransfers, bridge);

    wire::FileTransferStart start;
    start.set_transfer_id(bridge->transferId);
    start.set_direction(direction);
    start.set_path(path);
    if (direction == wire::FileTransferStart::UPLOAD) {
        start.set_overwrite(overwrite);
    }
    if (!(co_await dispatchDeviceFileTransfer(worker, runtime, deviceId, std::move(start)))) {
        out.status = FileSessionOpenStatus::kDeviceUnavailable;
        co_return out;
    }

    auto connected = co_await bridge->connectedReceiver->wait({.timeout_ = std::chrono::seconds(15), .stop_token_ = stop});
    if (!connected.has_value() || !connected.value()) {
        out.status = FileSessionOpenStatus::kTimeout;
        co_return out;
    }

    auto firstRaw = co_await bridge->toHttp.second.receive({.timeout_ = metadataTimeout, .stop_token_ = stop});
    if (!firstRaw.has_value()) {
        out.status = FileSessionOpenStatus::kAborted;
        co_return out;
    }
    const auto firstFrame = protocol::decodeFileTransferFrame(firstRaw.value());
    if (!firstFrame) {
        out.status = FileSessionOpenStatus::kProtocolError;
        co_return out;
    }
    if (firstFrame->has_finish()) {
        out.status = FileSessionOpenStatus::kAgentError;
        out.agentError = firstFrame->finish().error();
        co_return out;
    }
    if (!firstFrame->has_meta()) {
        out.status = FileSessionOpenStatus::kProtocolError;
        co_return out;
    }

    out.status = FileSessionOpenStatus::kOk;
    out.meta = firstFrame->meta();
    out.lease = std::move(lease);
    co_return out;
}
} // namespace ultraterimal::server
