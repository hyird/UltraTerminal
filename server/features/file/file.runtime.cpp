#include "features/file/file.runtime.h"

#include <list>
#include <mutex>
#include <stdexcept>
#include <unordered_map>

#include "config/server.runtime.h"
#include "features/control/control.runtime.h"
#include "features/control/device_dispatch.runtime.h"
#include "modules/identity/identity.service.h"

namespace ultraterimal::server {
// The same lock serializes the single pairing decision and both peers' close.
struct FileAdmissions {
    // Pace connection setup, not the data streams. A burst of file opens
    // must not exhaust the pre-authentication slots used by interactive peers.
    static constexpr auto kOpeningWindow = kNativeHandshakesPerIp / 2;
    struct Entry;
    struct Waiting {
        Entry& entry;
        Mailbox<bool>::Reply ready;
        std::size_t bytes;
    };
    struct Lane {
        std::size_t opening = 0;
        std::size_t queuedBytes = 0;
        std::list<Waiting> queue;
    };
    struct Entry {
        std::string device;
        std::weak_ptr<FileTransferBridge> bridge;
        bool pending = true;
        std::optional<std::list<Waiting>::iterator> waiting;
    };
    std::mutex mutex;
    std::unordered_map<std::string, Entry> active;
    std::unordered_map<std::string, Lane> lanes;

    void release(Entry& entry) noexcept {
        if (!std::exchange(entry.pending, false)) {
            return;
        }
        const auto it = lanes.find(entry.device);
        auto& lane = it->second;
        if (entry.waiting) {
            lane.queuedBytes -= (*entry.waiting)->bytes;
            lane.queue.erase(*entry.waiting);
        } else if (!lane.queue.empty()) {
            auto& next = lane.queue.front();
            next.entry.waiting.reset();
            lane.queuedBytes -= next.bytes;
            (void)next.ready.complete(true);
            lane.queue.pop_front();
        } else if (--lane.opening == 0) {
            lanes.erase(it);
        }
    }

    std::shared_ptr<FileTransferBridge> claim(const std::string& id, const std::string& device) {
        const auto it = active.find(id);
        if (it == active.end() || !it->second.pending || it->second.waiting || it->second.device != device) {
            return {};
        }
        release(it->second);
        return it->second.bridge.lock();
    }
};

FileTransferHub::FileTransferHub() : admissions_(std::make_shared<FileAdmissions>()) {}

std::shared_ptr<FileTransferBridge> FileTransferHub::create(const std::string& deviceId, ruvia::worker_ref httpWorker, std::size_t pathBytes) {
    auto bridge = std::make_shared<FileTransferBridge>(randomToken(), httpWorker);
    std::lock_guard lock(admissions_->mutex);
    auto& lane = admissions_->lanes[deviceId];
    const auto bytes = sizeof(FileTransferBridge) + sizeof(FileAdmissions::Entry) + pathBytes + bridge->transferId.size();
    if (lane.opening == FileAdmissions::kOpeningWindow) {
        if (bytes > ControlConnection::kQueueBytes - lane.queuedBytes) {
            return {};
        }
        bridge->dispatch_.emplace(std::move(httpWorker));
    }
    const auto [it, inserted] = admissions_->active.try_emplace(bridge->transferId, deviceId, bridge);
    if (!inserted) {
        throw std::runtime_error("Duplicate file transfer identifier");
    }
    if (bridge->dispatch_) {
        try {
            auto& entry = it->second;
            entry.waiting = lane.queue.emplace(lane.queue.end(), entry, bridge->dispatch_->reply(), bytes);
            lane.queuedBytes += bytes;
        } catch (...) {
            admissions_->active.erase(it);
            throw;
        }
    } else {
        ++lane.opening;
    }
    bridge->admissions_ = admissions_;
    return bridge;
}

ruvia::task<bool> FileTransferBridge::waitForDispatch(ruvia::operation_options options) {
    if (!dispatch_) {
        co_return !options.stop_token_.stop_requested();
    }
    co_return (co_await dispatch_->receive(std::move(options))).has_value();
}

void FileTransferBridge::close() noexcept {
    if (!admissions_) {
        return;
    }
    {
        std::lock_guard lock(admissions_->mutex);
        const auto it = admissions_->active.find(transferId);
        if (it == admissions_->active.end()) {
            return;
        }
        admissions_->release(it->second);
        admissions_->active.erase(it);
    }
    if (dispatch_) {
        dispatch_->close();
    }
    connected.close();
    if (toAgent) {
        toAgent->close();
    }
    toHttp.close();
}

std::shared_ptr<FileTransferBridge> FileTransferHub::pair(const std::string& transferId, const std::string& deviceId, ruvia::worker_ref agentWorker) {
    std::shared_ptr<FileTransferBridge> bridge;
    {
        std::lock_guard lock(admissions_->mutex);
        bridge = admissions_->claim(transferId, deviceId);
        if (!bridge) {
            return {};
        }
        bridge->toAgent.emplace(std::move(agentWorker), 8);
        if (bridge->connected.reply().complete(FilePairStatus::kPaired)) {
            return bridge;
        }
    }
    bridge->close();
    return {};
}

bool FileTransferHub::reject(const wire::FileTransferRejected& rejection, const std::string& deviceId) {
    std::shared_ptr<FileTransferBridge> bridge;
    bool delivered;
    {
        std::lock_guard lock(admissions_->mutex);
        bridge = admissions_->claim(rejection.transfer_id(), deviceId);
        if (!bridge) {
            return false;
        }
        delivered = bridge->connected.reply().complete(rejection.reason() == wire::FileTransferRejected::BUSY ? FilePairStatus::kBusy : FilePairStatus::kSetupFailed);
    }
    bridge->close();
    return delivered;
}

ruvia::task<FileSessionOpenResult> FileTransferHub::open(const ruvia::worker_ref& worker, const std::string& deviceId, const std::string& path, FileSessionOpenOptions options, ruvia::stop_token stop, Dispatch dispatch) {
    // Legacy agents silently dropped Start while eight transfers (including
    // sockets draining after Finish) were still active. Admission to the
    // control queue is not acknowledgement by the agent.
    ruvia::operation_deadline setup;
    for (unsigned attempt = 0; attempt < 2 && !stop.stop_requested() && !setup.expired(); ++attempt) {
        FileSessionOpenResult out;
        FileTransferLease lease(create(deviceId, worker, path.size()));
        const auto& bridge = lease.bridge;
        if (!bridge || !(co_await bridge->waitForDispatch({.timeout_ = setup.constrained_by(std::chrono::seconds(15)).timeout(), .stop_token_ = stop}))) {
            out.status = stop.stop_requested() ? FileSessionOpenStatus::kAborted : FileSessionOpenStatus::kDeviceBusy;
            co_return out;
        }
        if (stop.stop_requested() || setup.expired()) {
            break;
        }

        wire::FileTransferStart start;
        start.set_transfer_id(bridge->transferId);
        start.set_direction(options.direction);
        start.set_path(path);
        if (options.direction == wire::FileTransferStart::UPLOAD) {
            start.set_overwrite(options.overwrite);
        }
        const auto dispatched = co_await dispatch(deviceId, std::move(start), stop);
        if (stop.stop_requested()) {
            co_return out;
        }
        if (!dispatched) {
            out.status = dispatched.error() == DispatchError::kUnavailable ? FileSessionOpenStatus::kDeviceUnavailable : FileSessionOpenStatus::kDispatchFailed;
            co_return out;
        }

        // Share the original pairing + metadata budget. A retry must retire
        // its predecessor's ID and both queues before dispatching a new ID.
        if (attempt == 0) {
            setup = ruvia::operation_deadline(std::chrono::steady_clock::now() + options.pairingTimeout + options.metadataTimeout);
        }
        const auto connected = co_await bridge->connected.receive({.timeout_ = setup.constrained_by(options.pairingTimeout).timeout(), .stop_token_ = stop}, MailboxTimeout::kCloseIfEmpty);
        if (connected.status() == ruvia::wait_status::timed_out) {
            continue;
        }
        if (!connected.has_value() || stop.stop_requested()) {
            co_return out;
        }
        if (connected.value() != FilePairStatus::kPaired) {
            out.status = connected.value() == FilePairStatus::kBusy ? FileSessionOpenStatus::kDeviceBusy : FileSessionOpenStatus::kAborted;
            co_return out;
        }

        const auto firstRaw = co_await bridge->toHttp.receive({.timeout_ = setup.constrained_by(options.metadataTimeout).timeout(), .stop_token_ = stop}, MailboxTimeout::kCloseIfEmpty);
        if (firstRaw.status() == ruvia::wait_status::timed_out) {
            continue;
        }
        if (!firstRaw.has_value() || stop.stop_requested()) {
            co_return out;
        }
        auto firstFrame = protocol::decodeFileTransferFrame(firstRaw.value());
        if (firstFrame && firstFrame->has_finish() && !firstFrame->finish().success() && firstFrame->finish().error() != wire::FILE_ERROR_NONE) {
            out.status = FileSessionOpenStatus::kAgentError;
            out.agentError = firstFrame->finish().error();
            co_return out;
        }
        if (!firstFrame || !firstFrame->has_meta() ||
            (options.direction == wire::FileTransferStart::UPLOAD && (firstFrame->meta().archive_zip() || firstFrame->meta().size() || !protocol::validFileListName(firstFrame->meta().filename())))) {
            out.status = FileSessionOpenStatus::kProtocolError;
            co_return out;
        }

        // Only this lease can receive upload bytes or a commit request. No
        // failure after handing it to HTTP/MCP can restart the transfer.
        out.status = FileSessionOpenStatus::kOk;
        out.meta.Swap(firstFrame->mutable_meta());
        out.lease.bridge = std::move(lease.bridge);
        co_return out;
    }
    FileSessionOpenResult out;
    out.status = stop.stop_requested() ? FileSessionOpenStatus::kAborted : FileSessionOpenStatus::kTimeout;
    co_return out;
}

ruvia::task<FileSessionOpenResult> openFileTransferSession(const ruvia::worker_ref& worker,
                                                           ServerRuntime& runtime,
                                                           const std::string& deviceId,
                                                           wire::FileTransferStart::Direction direction,
                                                           const std::string& path,
                                                           bool overwrite,
                                                           ruvia::stop_token stop,
                                                           std::chrono::seconds metadataTimeout) {
    return runtime.shared->fileTransfers.open(worker, deviceId, path, {direction, overwrite, metadataTimeout}, std::move(stop),
                                              [&worker, &runtime](const std::string& id, wire::FileTransferStart start, ruvia::stop_token token) {
                                                  return dispatchDeviceFileTransfer(worker, runtime, id, std::move(start), std::move(token));
                                              });
}
} // namespace ultraterimal::server
