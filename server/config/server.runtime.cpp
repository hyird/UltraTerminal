#include "server.runtime.h"

#include <spdlog/spdlog.h>

namespace ultraterimal::server {
namespace {
DeviceOnlineState makeOnlineState(const ControlConnection& conn) {
    return DeviceOnlineState{
        true,
        conn.agentVersion,
        conn.platform,
        conn.capabilities.capture_available(),
        conn.capabilities.terminal() || (conn.capabilities.ssh() && conn.capabilities.conpty()),
        conn.capabilities.windows_login_settings(),
        conn.capabilities.exec_command(),
        conn.capabilities.desktop_automation(),
        conn.capabilities.file_transfer(),
    };
}
} // namespace

ruvia::web_worker_ref resolveWebWorker(std::string_view key) {
    const auto workers = ruvia::app().worker_refs();
    if (workers.empty()) {
        return {};
    }
    return ruvia::app().worker_for(key);
}

void publishClusterStatus(ServerRuntime& local, const std::string& event) {
    const auto workers = ruvia::app().worker_refs();
    if (workers.empty()) {
        local.status.publish(event);
        return;
    }
    for (const auto& worker : workers) {
        if (worker.is_current()) {
            local.status.publish(event);
        } else {
            (void)worker.post([event](ruvia::web_worker_context& ctx) -> ruvia::task<void> {
                ctx.worker_state<ServerRuntime>().status.publish(event);
                co_return;
            });
        }
    }
}

ruvia::task<DeviceOnlineState> queryDeviceOnlineState(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId) {
    const auto target = resolveWebWorker(deviceId);
    auto result = co_await callOnWebWorker<DeviceOnlineState>(caller, local, target, [deviceId](ServerRuntime& rt) {
        const auto it = rt.controlConnections.find(deviceId);
        if (it == rt.controlConnections.end() || !it->second->ready) {
            return DeviceOnlineState{};
        }
        return makeOnlineState(*it->second);
    });
    co_return result.value_or(DeviceOnlineState{});
}

ruvia::task<std::unordered_map<std::string, DeviceOnlineState>> queryDeviceOnlineStates(const ruvia::worker_ref& caller, ServerRuntime& local, const std::vector<std::string>& deviceIds) {
    std::unordered_map<std::string, DeviceOnlineState> states;
    const auto workers = ruvia::app().worker_refs();
    if (workers.size() <= 1) {
        for (const auto& id : deviceIds) {
            const auto it = local.controlConnections.find(id);
            if (it != local.controlConnections.end() && it->second->ready) {
                states.emplace(id, makeOnlineState(*it->second));
            }
        }
        co_return states;
    }
    std::unordered_map<ruvia::worker_id_type, std::pair<ruvia::web_worker_ref, std::vector<std::string>>> buckets;
    for (const auto& id : deviceIds) {
        auto worker = ruvia::app().worker_for(id);
        auto& bucket = buckets[worker.id()];
        bucket.first = std::move(worker);
        bucket.second.push_back(id);
    }
    using BucketResult = std::vector<std::pair<std::string, DeviceOnlineState>>;
    std::vector<ruvia::one_shot_receiver<WorkerRpcOutcome<BucketResult>>> pending;
    pending.reserve(buckets.size());
    for (auto& [workerId, bucket] : buckets) {
        if (!bucket.first.valid() || bucket.first.is_current()) {
            for (const auto& id : bucket.second) {
                const auto it = local.controlConnections.find(id);
                if (it != local.controlConnections.end() && it->second->ready) {
                    states.emplace(id, makeOnlineState(*it->second));
                }
            }
            continue;
        }
        auto [completion, receiver] = ruvia::make_one_shot<WorkerRpcOutcome<BucketResult>>(caller);
        if (bucket.first.post([ids = std::move(bucket.second), guard = WorkerRpcGuard<BucketResult>(std::move(completion))](ruvia::web_worker_context& ctx) mutable -> ruvia::task<void> {
                            WorkerRpcOutcome<BucketResult> outcome;
                            try {
                                auto& rt = ctx.worker_state<ServerRuntime>();
                                BucketResult out;
                                out.reserve(ids.size());
                                for (const auto& id : ids) {
                                    const auto it = rt.controlConnections.find(id);
                                    if (it != rt.controlConnections.end() && it->second->ready) {
                                        out.emplace_back(id, makeOnlineState(*it->second));
                                    }
                                }
                                outcome.value.emplace(std::move(out));
                            } catch (...) {
                                outcome.failure = std::current_exception();
                            }
                            guard.answer(std::move(outcome));
                            co_return;
                        })
                .accepted()) {
            pending.push_back(std::move(receiver));
        }
    }
    for (auto& receiver : pending) {
        auto result = co_await receiver.wait();
        if (result.has_value()) {
            auto outcome = std::move(result).take_value();
            if (!outcome.aborted && !outcome.failure && outcome.value) {
                for (auto& [id, st] : *outcome.value) {
                    states.emplace(std::move(id), std::move(st));
                }
            }
        }
    }
    co_return states;
}

void closeDeviceControl(ServerRuntime& local, const std::string& deviceId) {
    const auto target = resolveWebWorker(deviceId);
    if (!target.valid() || target.is_current()) {
        if (const auto it = local.controlConnections.find(deviceId); it != local.controlConnections.end()) {
            it->second->close();
        }
        return;
    }
    (void)target.post([deviceId](ruvia::web_worker_context& ctx) -> ruvia::task<void> {
        auto& rt = ctx.worker_state<ServerRuntime>();
        if (const auto it = rt.controlConnections.find(deviceId); it != rt.controlConnections.end()) {
            it->second->close();
        }
        co_return;
    });
}

void sendDeviceSessionClose(ServerRuntime& local, const std::string& deviceId, const std::string& sessionId, std::string reason) {
    const auto sendLocal = [deviceId, sessionId, reason = std::move(reason)](ServerRuntime& rt) {
        const auto it = rt.controlConnections.find(deviceId);
        if (it == rt.controlConnections.end()) {
            return;
        }
        wire::Envelope command;
        command.set_session_id(sessionId);
        command.mutable_session_close()->set_reason(reason);
        if (!it->second->enqueue(std::move(command))) {
            it->second->close();
        }
    };
    const auto target = resolveWebWorker(deviceId);
    if (!target.valid() || target.is_current()) {
        sendLocal(local);
        return;
    }
    (void)target.post([sendLocal = std::move(sendLocal)](ruvia::web_worker_context& ctx) -> ruvia::task<void> {
        sendLocal(ctx.worker_state<ServerRuntime>());
        co_return;
    });
}

ruvia::task<DeviceUpdateResult> dispatchDeviceUpdate(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, const std::string& userId, const AgentRelease& release) {
    const auto target = resolveWebWorker(deviceId);
    auto result = co_await callOnWebWorker<DeviceUpdateResult>(caller, local, target, [deviceId, userId, release](ServerRuntime& rt) {
        const auto found = rt.controlConnections.find(deviceId);
        if (found == rt.controlConnections.end() || !found->second->ready || !found->second->capabilities.agent_update()) {
            return DeviceUpdateResult{DeviceUpdateDispatch::kOffline, {}};
        }
        const auto connection = found->second;
        if (!protocol::newerUpdate(release.update, connection->agentVersion)) {
            return DeviceUpdateResult{DeviceUpdateDispatch::kCurrent, connection->agentVersion};
        }
        if (!connection->updatePending) {
            wire::Envelope command;
            *command.mutable_agent_update() = release.update;
            if (!connection->enqueue(std::move(command))) {
                return DeviceUpdateResult{DeviceUpdateDispatch::kBusy, {}};
            }
            connection->updatePending = true;
            spdlog::info("agent_update_requested user_id={} device_id={} version={}", userId, deviceId, release.update.version());
        }
        return DeviceUpdateResult{DeviceUpdateDispatch::kRequested, release.update.version()};
    });
    co_return result.value_or(DeviceUpdateResult{DeviceUpdateDispatch::kOffline, {}});
}

namespace {
template <typename Response, typename CapabilityCheck, typename Fn>
ruvia::task<std::optional<Response>> callControlAsync(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, CapabilityCheck&& checkCapability, Fn&& fn) {
    const auto target = resolveWebWorker(deviceId);
    co_return co_await callAsyncOnWebWorker<Response>(caller, local, target, [deviceId, checkCapability = std::forward<CapabilityCheck>(checkCapability), fn = std::forward<Fn>(fn)](ServerRuntime& rt) mutable -> ruvia::task<std::optional<Response>> {
        const auto found = rt.controlConnections.find(deviceId);
        if (found == rt.controlConnections.end() || !found->second->ready || !checkCapability(found->second->capabilities)) {
            co_return std::nullopt;
        }
        const auto connection = found->second;
        co_return co_await fn(*connection);
    });
}
} // namespace

ruvia::task<std::optional<wire::WindowsLoginResult>> requestDeviceWindowsLogin(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::WindowsLoginRequest request) {
    co_return co_await callControlAsync<wire::WindowsLoginResult>(
        caller, local, deviceId, [](const wire::Capabilities& caps) { return caps.windows_login_settings(); },
        [request = std::move(request)](ControlConnection& conn) mutable { return conn.windowsLogin(std::move(request)); });
}

ruvia::task<std::optional<wire::FileListResult>> requestDeviceFileList(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::FileListRequest request) {
    co_return co_await callControlAsync<wire::FileListResult>(
        caller, local, deviceId, [](const wire::Capabilities& caps) { return caps.file_transfer(); },
        [request = std::move(request)](ControlConnection& conn) mutable { return conn.fileList(std::move(request)); });
}

ruvia::task<std::optional<wire::FileStatResult>> requestDeviceFileStat(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::FileStatRequest request) {
    co_return co_await callControlAsync<wire::FileStatResult>(
        caller, local, deviceId, [](const wire::Capabilities& caps) { return caps.file_transfer(); },
        [request = std::move(request)](ControlConnection& conn) mutable { return conn.fileStat(std::move(request)); });
}

ruvia::task<bool> dispatchDeviceFileTransfer(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::FileTransferStart request) {
    const auto target = resolveWebWorker(deviceId);
    auto result = co_await callOnWebWorker<bool>(caller, local, target, [deviceId, request = std::move(request)](ServerRuntime& rt) mutable {
        const auto found = rt.controlConnections.find(deviceId);
        if (found == rt.controlConnections.end() || !found->second->ready || !found->second->capabilities.file_transfer()) {
            return false;
        }
        return found->second->enqueueFileTransfer(std::move(request));
    });
    co_return result.value_or(false);
}

ruvia::task<std::optional<wire::ExecCommandResult>> requestDeviceExecCommand(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::ExecCommandRequest request) {
    co_return co_await callControlAsync<wire::ExecCommandResult>(
        caller, local, deviceId, [](const wire::Capabilities& caps) { return caps.exec_command(); },
        [request = std::move(request)](ControlConnection& conn) mutable { return conn.execCommand(std::move(request)); });
}

ruvia::task<std::optional<wire::DesktopActionResult>> requestDeviceDesktopAction(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::DesktopActionRequest request) {
    co_return co_await callControlAsync<wire::DesktopActionResult>(
        caller, local, deviceId, [](const wire::Capabilities& caps) { return caps.desktop_automation(); },
        [request = std::move(request)](ControlConnection& conn) mutable { return conn.desktopAction(std::move(request)); });
}

ruvia::task<bool> dispatchDeviceDesktopSnapshot(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::DesktopSnapshotStart request) {
    const auto target = resolveWebWorker(deviceId);
    auto result = co_await callOnWebWorker<bool>(caller, local, target, [deviceId, request = std::move(request)](ServerRuntime& rt) mutable {
        const auto found = rt.controlConnections.find(deviceId);
        if (found == rt.controlConnections.end() || !found->second->ready || !found->second->capabilities.desktop_automation()) {
            return false;
        }
        return found->second->enqueueDesktopSnapshot(std::move(request));
    });
    co_return result.value_or(false);
}

ruvia::task<DeviceRestartCapability> queryDeviceRestartCapability(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId) {
    const auto target = resolveWebWorker(deviceId);
    auto result = co_await callOnWebWorker<DeviceRestartCapability>(caller, local, target, [deviceId](ServerRuntime& rt) {
        const auto current = rt.controlConnections.find(deviceId);
        if (current == rt.controlConnections.end() || !current->second->ready || !current->second->capabilities.system_restart()) {
            return DeviceRestartCapability{};
        }
        return DeviceRestartCapability{true, current->second->capabilities.boot_time_unix_seconds()};
    });
    co_return result.value_or(DeviceRestartCapability{});
}

ruvia::task<bool> enqueueDeviceRestart(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::WindowsRestartRequest request) {
    const auto target = resolveWebWorker(deviceId);
    auto result = co_await callOnWebWorker<bool>(caller, local, target, [deviceId, request = std::move(request)](ServerRuntime& rt) mutable {
        const auto current = rt.controlConnections.find(deviceId);
        return current != rt.controlConnections.end() && current->second->ready && current->second->enqueueRestart(std::move(request));
    });
    co_return result.value_or(false);
}

ruvia::task<DeviceSessionCapabilities> queryDeviceSessionCapabilities(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::SessionKind kind, bool writeControl, std::uint32_t inputContract) {
    const auto target = resolveWebWorker(deviceId);
    auto result = co_await callOnWebWorker<DeviceSessionCapabilities>(caller, local, target, [deviceId, kind, writeControl, inputContract](ServerRuntime& rt) {
        const auto found = rt.controlConnections.find(deviceId);
        if (found == rt.controlConnections.end() || !found->second->ready) {
            return DeviceSessionCapabilities{};
        }
        const auto& caps = found->second->capabilities;
        const bool inputSupported = caps.capture_available() && caps.desktop_input_contract() == 2;
        const bool terminalSupported = caps.terminal() || (caps.ssh() && caps.conpty());
        const bool requestedSupported = kind == wire::DESKTOP ? (caps.capture_available() && (!writeControl || caps.desktop_input_contract() == inputContract))
                                                              : (kind == wire::SSH ? terminalSupported : false);
        return DeviceSessionCapabilities{true, inputSupported, requestedSupported};
    });
    co_return result.value_or(DeviceSessionCapabilities{});
}

ruvia::task<bool> dispatchSessionOpen(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::Envelope openCommand, const std::vector<std::string>& preemptedSessions) {
    const auto target = resolveWebWorker(deviceId);
    auto result = co_await callOnWebWorker<bool>(caller, local, target, [deviceId, openCommand = std::move(openCommand), preemptedSessions](ServerRuntime& rt) mutable {
        const auto found = rt.controlConnections.find(deviceId);
        if (found == rt.controlConnections.end() || !found->second->ready) {
            return false;
        }
        const auto control = found->second;
        for (const auto& sessionId : preemptedSessions) {
            wire::Envelope close;
            close.set_session_id(sessionId);
            close.mutable_session_close()->set_reason("preempted");
            if (!control->enqueue(std::move(close))) {
                control->close();
                return false;
            }
        }
        return control->enqueue(std::move(openCommand));
    });
    co_return result.value_or(false);
}

void closeDesktopSession(ServerRuntime& local, const std::string& sessionId, DesktopCloseReason reason, DesktopCloseOrigin origin) {
    const auto target = resolveWebWorker(sessionId);
    if (!target.valid() || target.is_current()) {
        if (const auto it = local.desktopSessions.find(sessionId); it != local.desktopSessions.end()) {
            it->second->close(reason, origin);
        }
        return;
    }
    (void)target.post([sessionId, reason, origin](ruvia::web_worker_context& ctx) -> ruvia::task<void> {
        auto& rt = ctx.worker_state<ServerRuntime>();
        if (const auto it = rt.desktopSessions.find(sessionId); it != rt.desktopSessions.end()) {
            it->second->close(reason, origin);
        }
        co_return;
    });
}

void closeTerminalSession(ServerRuntime& local, const std::string& sessionId, TerminalCloseReason reason) {
    const auto target = resolveWebWorker(sessionId);
    if (!target.valid() || target.is_current()) {
        if (const auto it = local.terminalSessions.find(sessionId); it != local.terminalSessions.end()) {
            it->second->close(reason);
        }
        return;
    }
    (void)target.post([sessionId, reason](ruvia::web_worker_context& ctx) -> ruvia::task<void> {
        auto& rt = ctx.worker_state<ServerRuntime>();
        if (const auto it = rt.terminalSessions.find(sessionId); it != rt.terminalSessions.end()) {
            it->second->close(reason);
        }
        co_return;
    });
}
} // namespace ultraterimal::server
