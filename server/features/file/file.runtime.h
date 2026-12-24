#pragma once
#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <ruvia/move_only_function.h>
#include <ruvia/task.h>
#include <ruvia/task_group.h>

#include "common/dispatch.types.h"
#include "common/mailbox.h"
#include "common/task_group.h"
#include "features/native/native.transport.h"
#include "ultraterimal/protocol/file.protocol.h"

namespace ultraterimal::server {
struct ServerRuntime;
struct FileAdmissions;
enum class FilePairStatus { kPaired,
                            kBusy,
                            kSetupFailed };

struct FileTransferBridge {
    const std::string transferId;
    Mailbox<std::string> toHttp;
    std::optional<Mailbox<std::string>> toAgent;
    Mailbox<FilePairStatus> connected;

    FileTransferBridge(std::string id, ruvia::worker_ref httpWorker)
        : transferId(std::move(id)), toHttp(httpWorker, 8), connected(std::move(httpWorker)) {}
    ~FileTransferBridge() { close(); }
    ruvia::task<bool> waitForDispatch(ruvia::operation_options options);
    void close() noexcept;

  private:
    friend class FileTransferHub;
    std::shared_ptr<FileAdmissions> admissions_;
    std::optional<Mailbox<bool>> dispatch_;
};

// Either peer leaving must wake the other even while it holds its own reference.
struct FileTransferLease {
    std::shared_ptr<FileTransferBridge> bridge;
    explicit FileTransferLease(std::shared_ptr<FileTransferBridge> value = {}) : bridge(std::move(value)) {}
    FileTransferLease(FileTransferLease&&) noexcept = default;
    FileTransferLease& operator=(FileTransferLease&&) = delete;
    ~FileTransferLease() {
        if (bridge) {
            bridge->close();
        }
    }
};

enum class FileSessionOpenStatus {
    kOk,
    kDeviceBusy,
    kDispatchFailed,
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
    FileTransferLease lease{};
};

struct FileSessionOpenOptions {
    wire::FileTransferStart::Direction direction;
    bool overwrite;
    std::chrono::milliseconds metadataTimeout;
    std::chrono::milliseconds pairingTimeout = std::chrono::seconds(15);
};

class FileTransferHub {
  public:
    using Dispatch = ruvia::move_only_function<ruvia::task<DispatchResult<void>>(const std::string&, wire::FileTransferStart, ruvia::stop_token)>;

    FileTransferHub();
    std::shared_ptr<FileTransferBridge> create(const std::string& deviceId, ruvia::worker_ref httpWorker, std::size_t pathBytes);
    std::shared_ptr<FileTransferBridge> pair(const std::string& transferId, const std::string& deviceId, ruvia::worker_ref agentWorker);
    bool reject(const wire::FileTransferRejected& rejection, const std::string& deviceId);
    ruvia::task<FileSessionOpenResult> open(const ruvia::worker_ref& worker, const std::string& deviceId, const std::string& path, FileSessionOpenOptions options, ruvia::stop_token stop, Dispatch dispatch);

  private:
    std::shared_ptr<FileAdmissions> admissions_;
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
    const auto first = co_await socket.read(std::chrono::seconds(15));
    if (!first || !first->is_binary()) {
        co_return;
    }
    const auto hello = protocol::decodeFileTransferFrame(first->text());
    if (!hello || !hello->has_hello()) {
        co_return;
    }
    FileTransferLease guard(hub.pair(hello->hello().transfer_id(), deviceId, context.worker()));
    const auto& bridge = guard.bridge;
    if (!bridge) {
        co_return;
    }

    co_await runTaskGroup(
        context.worker(),
        [&](ruvia::task_group& scope) -> ruvia::task<void> {
            scope.spawn([](Connection* sock, std::shared_ptr<FileTransferBridge> br, ruvia::task_group* sc) -> ruvia::task<void> {
                try {
                    while (!sc->stop_requested()) {
                        auto incoming = co_await br->toAgent->receive({.stop_token_ = sc->token()});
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
                    // Uploads send no inbound frame between metadata and the
                    // final receipt. The HTTP/MCP lease bounds each wait and
                    // closing it wakes the writer, which aborts this read.
                    auto msg = co_await socket.read();
                    if (!msg || !msg->is_binary()) {
                        break;
                    }
                    if (!(co_await bridge->toHttp.send(msg->takeBytes(), {.stop_token_ = scope.token()}))) {
                        break;
                    }
                }
            } catch (...) {
            }
            bridge->close();
            socket.abort();
        },
        [&] {
            bridge->close();
            socket.abort();
        });
}
} // namespace ultraterimal::server
