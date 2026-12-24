#include "device_dispatch.runtime.h"

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>

#include "common/worker_rpc.h"
#include "config/server.runtime.h"
#include "ultraterimal/protocol/file.protocol.h"
#include "ultraterimal/protocol/update.protocol.h"

namespace ultraterimal::server {
namespace {
const std::shared_ptr<ControlConnection>* readyConnection(ServerRuntime& runtime, const std::string& id) {
    const auto& connections = runtime.live->controlConnections;
    const auto found = connections.find(id);
    return found != connections.end() && found->second->ready ? &found->second : nullptr;
}
DeviceOnlineState makeOnlineState(const ControlConnection& conn) {
    const auto& caps = conn.capabilities;
    return {true, conn.agentVersion, conn.platform, caps.capture_available(), caps.terminal(), caps.windows_login_settings(), caps.exec_command(), caps.desktop_automation(), caps.file_transfer(), caps.agent_update()};
}

template <typename Fn>
ruvia::task<DispatchResult<void>> enqueueControl(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& id, Fn enqueue) {
    auto delivered = co_await callOnWebWorker<DispatchResult<void>>(caller, local, resolveWebWorker(id), [id, enqueue = std::move(enqueue)](ServerRuntime& runtime) mutable -> DispatchResult<void> {
        const auto connection = readyConnection(runtime, id);
        if (!connection) {
            return tl::unexpected(DispatchError::kUnavailable);
        }
        return enqueue(**connection);
    });
    if (!delivered) {
        co_return tl::unexpected(delivered.error());
    }
    co_return *delivered;
}
DispatchResult<void> accepted(bool queued) {
    if (!queued) {
        return tl::unexpected(DispatchError::kQueueFull);
    }
    return {};
}

template <typename Request, typename Response>
ruvia::task<DispatchResult<Response>> requestControl(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& id, Request request,
                                                     bool (wire::Capabilities::*supports)() const,
                                                     ruvia::task<std::optional<Response>> (ControlConnection::*send)(Request)) {
    auto delivered = co_await callOnWebWorker<DispatchResult<Response>>(caller, local, resolveWebWorker(id), [id, request = std::move(request), supports, send](ServerRuntime& runtime) mutable -> ruvia::task<DispatchResult<Response>> {
        const auto found = readyConnection(runtime, id);
        if (!found || !((*found)->capabilities.*supports)()) {
            co_return tl::unexpected(DispatchError::kUnavailable);
        }
        // The connection may detach from the Worker map while awaiting a reply.
        const auto connection = *found;
        auto response = co_await ((*connection).*send)(std::move(request));
        if (!response) {
            co_return tl::unexpected(DispatchError::kNoResponse);
        }
        co_return std::move(*response);
    });
    if (!delivered) {
        co_return tl::unexpected(delivered.error());
    }
    co_return std::move(*delivered);
}
} // namespace

ruvia::task<DispatchResult<DeviceOnlineState>> queryDeviceOnlineState(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId) {
    return callOnWebWorker<DeviceOnlineState>(caller, local, resolveWebWorker(deviceId), [deviceId](ServerRuntime& runtime) {
        const auto connection = readyConnection(runtime, deviceId);
        return connection ? makeOnlineState(**connection) : DeviceOnlineState{};
    });
}

ruvia::task<DispatchResult<DeviceOnlineStates>> queryDeviceOnlineStates(const ruvia::worker_ref& caller, ServerRuntime& local, const std::vector<std::string>& deviceIds) {
    struct Bucket {
        ruvia::web_worker_ref worker;
        std::vector<std::string> ids;
    };
    DeviceOnlineStates states;
    std::unordered_map<ruvia::worker_id, Bucket> remote;
    for (const auto& id : deviceIds) {
        auto worker = resolveWebWorker(id);
        if (!worker.valid()) {
            co_return tl::unexpected(DispatchError::kStopping);
        }
        if (worker.is_current()) {
            if (const auto connection = readyConnection(local, id)) {
                states.emplace(id, makeOnlineState(**connection));
            }
        } else {
            auto& bucket = remote[worker.id()];
            bucket.worker = std::move(worker);
            bucket.ids.push_back(id);
        }
    }
    if (remote.empty()) {
        co_return states;
    }
    const ruvia::operation_timeout deadline(std::chrono::steady_clock::now() + std::chrono::seconds(5));
    std::vector<Mailbox<WorkerRpcOutcome<DeviceOnlineStates>>> pending;
    pending.reserve(remote.size());
    for (auto& [workerId, bucket] : remote) {
        auto posted = postWorkerCall<DeviceOnlineStates>(caller, bucket.worker, [ids = std::move(bucket.ids)](ServerRuntime& runtime) mutable {
            DeviceOnlineStates online;
            for (auto& id : ids) {
                if (const auto connection = readyConnection(runtime, id)) {
                    online.emplace(std::move(id), makeOnlineState(**connection));
                }
            }
            return online;
        });
        if (!posted) {
            co_return tl::unexpected(posted.error());
        }
        pending.push_back(std::move(*posted));
    }
    for (auto& receiver : pending) {
        auto result = co_await awaitWorkerCall(receiver, {.timeout_ = deadline});
        if (!result) {
            co_return tl::unexpected(result.error());
        }
        states.merge(*result);
    }
    co_return states;
}

ruvia::task<DispatchResult<void>> dispatchDeviceUpdate(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::AgentUpdate update) {
    return enqueueControl(caller, local, deviceId, [update = std::move(update)](ControlConnection& connection) mutable -> DispatchResult<void> {
        if (!connection.capabilities.agent_update() || !protocol::newerUpdate(update, connection.agentVersion)) {
            return tl::unexpected(DispatchError::kUnavailable);
        }
        wire::Envelope command;
        *command.mutable_agent_update() = std::move(update);
        return accepted(connection.enqueue(std::move(command)));
    });
}
ruvia::task<DispatchResult<wire::WindowsLoginResult>> requestDeviceWindowsLogin(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::WindowsLoginRequest request) {
    return requestControl(caller, local, deviceId, std::move(request), &wire::Capabilities::windows_login_settings, &ControlConnection::windowsLogin);
}
ruvia::task<DispatchResult<wire::FileListResult>> requestDeviceFileList(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::FileListRequest request) {
    const std::string after(request.after());
    auto result = co_await requestControl(caller, local, deviceId, std::move(request), &wire::Capabilities::file_transfer, &ControlConnection::fileList);
    if (result && !after.empty() && result->entries_size() > 0 && !(protocol::fileListCursorKey(after) < protocol::fileListKey(result->entries(0)))) {
        co_return tl::unexpected(DispatchError::kNoResponse);
    }
    co_return result;
}
ruvia::task<DispatchResult<wire::FileStatResult>> requestDeviceFileStat(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::FileStatRequest request) {
    return requestControl(caller, local, deviceId, std::move(request), &wire::Capabilities::file_transfer, &ControlConnection::fileStat);
}
ruvia::task<DispatchResult<void>> dispatchDeviceFileTransfer(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::FileTransferStart request, ruvia::stop_token stop) {
    return enqueueControl(caller, local, deviceId, [request = std::move(request), stop = std::move(stop)](ControlConnection& connection) mutable -> DispatchResult<void> {
        if (stop.stop_requested()) {
            return tl::unexpected(DispatchError::kInterrupted);
        }
        if (!connection.capabilities.file_transfer()) {
            return tl::unexpected(DispatchError::kUnavailable);
        }
        return accepted(connection.enqueueFileTransfer(std::move(request)));
    });
}
ruvia::task<DispatchResult<wire::ExecCommandResult>> requestDeviceExecCommand(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::ExecCommandRequest request) {
    return requestControl(caller, local, deviceId, std::move(request), &wire::Capabilities::exec_command, &ControlConnection::execCommand);
}
ruvia::task<DispatchResult<wire::DesktopActionResult>> requestDeviceDesktopAction(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::DesktopActionRequest request) {
    return requestControl(caller, local, deviceId, std::move(request), &wire::Capabilities::desktop_automation, &ControlConnection::desktopAction);
}
ruvia::task<DispatchResult<void>> dispatchDeviceDesktopSnapshot(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::DesktopSnapshotStart request) {
    return enqueueControl(caller, local, deviceId, [request = std::move(request)](ControlConnection& connection) mutable -> DispatchResult<void> {
        if (!connection.capabilities.desktop_automation()) {
            return tl::unexpected(DispatchError::kUnavailable);
        }
        return accepted(connection.enqueueDesktopSnapshot(std::move(request)));
    });
}
ruvia::task<DispatchResult<DeviceRestartCapability>> queryDeviceRestartCapability(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId) {
    return callOnWebWorker<DeviceRestartCapability>(caller, local, resolveWebWorker(deviceId), [deviceId](ServerRuntime& runtime) {
        const auto connection = readyConnection(runtime, deviceId);
        if (!connection || !(*connection)->capabilities.system_restart()) {
            return DeviceRestartCapability{};
        }
        return DeviceRestartCapability{true, (*connection)->capabilities.boot_time_unix_seconds()};
    });
}
ruvia::task<DispatchResult<void>> enqueueDeviceRestart(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::WindowsRestartRequest request) {
    return enqueueControl(caller, local, deviceId, [request = std::move(request)](ControlConnection& connection) mutable {
        return accepted(connection.enqueueRestart(std::move(request)));
    });
}
ruvia::task<DispatchResult<DeviceSessionCapabilities>> queryDeviceSessionCapabilities(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::SessionKind kind, std::uint32_t inputContract) {
    return callOnWebWorker<DeviceSessionCapabilities>(caller, local, resolveWebWorker(deviceId), [deviceId, kind, inputContract](ServerRuntime& runtime) {
        const auto connection = readyConnection(runtime, deviceId);
        if (!connection) {
            return DeviceSessionCapabilities{};
        }
        const auto& caps = (*connection)->capabilities;
        return DeviceSessionCapabilities{
            .inputSupported = inputContract != 0 && caps.desktop_input_contract() == inputContract,
            .requestedSupported = kind == wire::DESKTOP ? caps.capture_available() : kind == wire::SSH && caps.terminal()};
    });
}
ruvia::task<DispatchResult<void>> dispatchSessionOpen(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::Envelope openCommand, std::vector<std::string> preemptedSessions) {
    return enqueueControl(caller, local, deviceId, [open = std::move(openCommand), preempted = std::move(preemptedSessions)](ControlConnection& control) mutable -> DispatchResult<void> {
        for (auto& sessionId : preempted) {
            wire::Envelope close;
            close.set_session_id(std::move(sessionId));
            close.mutable_session_close()->set_reason("preempted");
            if (!control.enqueue(std::move(close))) {
                control.close();
                return tl::unexpected(DispatchError::kQueueFull);
            }
        }
        return accepted(control.enqueue(std::move(open)));
    });
}
} // namespace ultraterimal::server
