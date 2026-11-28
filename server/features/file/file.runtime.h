#pragma once
#include <atomic>
#include <channel.h>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <one_shot.h>
#include <optional>
#include <string>
#include <task.h>
#include <task_scope.h>
#include <unordered_map>
#include <utility>

#include "features/native/native.transport.h"
#include "ultraterimal/protocol/file.protocol.h"

namespace ultraterimal::server {
struct ServerRuntime;
struct FileTransferBridge {
    std::string transferId;
    std::string deviceId;
    wire::FileTransferStart::Direction direction = wire::FileTransferStart::UNSPECIFIED;
    std::pair<ruvia::channel_sender<std::string>, ruvia::channel_receiver<std::string>> toHttp;
    std::optional<std::pair<ruvia::channel_sender<std::string>, ruvia::channel_receiver<std::string>>> toAgent;
    std::optional<ruvia::one_shot_completion<bool>> connectedCompletion;
    std::optional<ruvia::one_shot_receiver<bool>> connectedReceiver;
    std::mutex mutex;
    std::function<void()> onRelease;
    bool paired = false;
    bool closed = false;

    FileTransferBridge(std::string id, std::string device, wire::FileTransferStart::Direction dir, ruvia::worker_ref httpWorker, std::function<void()> release = {})
        : transferId(std::move(id)),
          deviceId(std::move(device)),
          direction(dir),
          toHttp(ruvia::make_channel<std::string>(httpWorker, {.capacity_ = 8})),
          onRelease(std::move(release)) {
        auto [completion, receiver] = ruvia::make_one_shot<bool>(httpWorker);
        connectedCompletion.emplace(std::move(completion));
        connectedReceiver.emplace(std::move(receiver));
    }
    ~FileTransferBridge() { close(); }

    void close() {
        std::optional<ruvia::one_shot_completion<bool>> pending;
        std::function<void()> release;
        {
            std::lock_guard lock(mutex);
            if (closed) {
                return;
            }
            closed = true;
            pending = std::move(connectedCompletion);
            release = std::move(onRelease);
            if (toAgent) {
                toAgent->first.close();
            }
        }
        toHttp.first.close();
        if (pending && pending->valid()) {
            (void)pending->complete(false);
        }
        if (release) {
            release();
        }
    }
};

class FileTransferHub {
  public:
    std::shared_ptr<FileTransferBridge> create(const std::string& deviceId, wire::FileTransferStart::Direction direction, ruvia::worker_ref httpWorker);
    std::shared_ptr<FileTransferBridge> pair(const std::string& transferId, const std::string& deviceId, ruvia::worker_ref agentWorker);
    void remove(const std::string& transferId);

  private:
    std::mutex mutex_;
    std::unordered_map<std::string, std::shared_ptr<FileTransferBridge>> pending_;
    std::shared_ptr<std::atomic<std::size_t>> activeCount_ = std::make_shared<std::atomic<std::size_t>>(0);
};

struct FileTransferLease {
    std::shared_ptr<FileTransferHub> hub;
    std::shared_ptr<FileTransferBridge> bridge;

    FileTransferLease() = default;
    FileTransferLease(std::shared_ptr<FileTransferHub> h, std::shared_ptr<FileTransferBridge> b)
        : hub(std::move(h)), bridge(std::move(b)) {}
    FileTransferLease(FileTransferLease&& other) noexcept = default;
    FileTransferLease& operator=(FileTransferLease&& other) noexcept {
        if (this != &other) {
            reset();
            hub = std::move(other.hub);
            bridge = std::move(other.bridge);
        }
        return *this;
    }
    FileTransferLease(const FileTransferLease&) = delete;
    FileTransferLease& operator=(const FileTransferLease&) = delete;
    ~FileTransferLease() { reset(); }

    void reset() noexcept {
        if (bridge) {
            if (hub) {
                hub->remove(bridge->transferId);
            }
            bridge->close();
            bridge.reset();
        }
        hub.reset();
    }
};

enum class FileSessionOpenStatus {
    kOk,
    kTooManyTransfers,
    kDeviceUnavailable,
    kTimeout,
    kAborted,
    kProtocolError,
    kAgentError,
};

struct FileSessionOpenResult {
    FileSessionOpenStatus status = FileSessionOpenStatus::kAborted;
    wire::FileErrorCode agentError = wire::FILE_ERROR_NONE;
    wire::FileTransferMeta meta;
    FileTransferLease lease;
};

ruvia::task<FileSessionOpenResult> openFileTransferSession(const ruvia::worker_ref& worker,
                                                           ServerRuntime& runtime,
                                                           const std::string& deviceId,
                                                           wire::FileTransferStart::Direction direction,
                                                           const std::string& path,
                                                           bool overwrite,
                                                           ruvia::stop_token stop,
                                                           std::chrono::seconds metadataTimeout);

template <typename Context, typename Connection>
ruvia::task<void> serveFileTransfer(Context& context, Connection& socket, FileTransferHub& hub, const std::string& deviceId) {
    const auto first = co_await [&]() {
        if constexpr (requires { socket.read(std::chrono::seconds(15)); }) {
            return socket.read(std::chrono::seconds(15));
        } else {
            return socket.read();
        }
    }();
    if (!first || !first->binary()) {
        co_return;
    }
    const auto hello = protocol::decodeFileTransferFrame(first->payload());
    if (!hello || !hello->has_hello()) {
        co_return;
    }
    auto bridge = hub.pair(hello->hello().transfer_id(), deviceId, context.worker());
    if (!bridge) {
        co_return;
    }
    struct BridgeGuard {
        std::shared_ptr<FileTransferBridge> bridge;
        ~BridgeGuard() { bridge->close(); }
    } guard{bridge};

    ruvia::task_scope scope(context.worker());
    bool scopeJoined = false;
    std::exception_ptr scopeFailure;
    try {
        scope.spawn([](Connection* sock, std::shared_ptr<FileTransferBridge> br, ruvia::task_scope* sc) -> ruvia::task<void> {
            try {
                while (!sc->stop_requested()) {
                    auto incoming = co_await br->toAgent->second.receive({.stop_token_ = sc->token()});
                    if (!incoming.has_value()) {
                        break;
                    }
                    co_await sock->binary(std::move(incoming).take_value());
                }
            } catch (...) {
            }
            br->close();
            sock->abort();
            sc->request_stop();
        }(&socket, bridge, &scope));

        try {
            while (!scope.stop_requested()) {
                auto msg = co_await [&]() {
                    if constexpr (requires { socket.read(std::chrono::seconds(90)); }) {
                        return socket.read(std::chrono::seconds(90));
                    } else {
                        return socket.read();
                    }
                }();
                if (!msg || !msg->binary()) {
                    break;
                }
                std::string payload(msg->payload());
                const auto sent = co_await bridge->toHttp.first.send_wait(std::move(payload), {.stop_token_ = scope.token()});
                if (!sent.accepted()) {
                    break;
                }
            }
        } catch (...) {
        }
        bridge->close();
        socket.abort();
        scope.request_stop();
        scopeJoined = true;
        co_await scope.join();
    } catch (...) {
        scopeFailure = std::current_exception();
        bridge->close();
        socket.abort();
    }
    if (!scopeJoined) {
        scope.request_stop();
        try {
            co_await scope.join();
        } catch (...) {
            if (!scopeFailure) {
                scopeFailure = std::current_exception();
            }
        }
    }
    if (scopeFailure) {
        std::rethrow_exception(scopeFailure);
    }
}
} // namespace ultraterimal::server
