#pragma once

#include <chrono>
#include <exception>
#include <string_view>

#include <ruvia/db_installer.h>
#include <ruvia/task.h>

#include "common/log.h"
#include "common/task_group.h"
#include "config/server.runtime.h"
#include "features/native/native.transport.h"
#include "features/status/status_dispatch.runtime.h"
#include "modules/identity/identity.service.h"
#include "ultraterimal/protocol/message.protocol.h"
#include "ultraterimal/protocol/platform.protocol.h"
#include "ultraterimal/protocol/update.protocol.h"
namespace ultraterimal::server {
namespace {
constexpr auto kControlLivenessTimeout = std::chrono::seconds(60);
struct ConnectionLease {
    std::unordered_map<std::string, std::shared_ptr<ControlConnection>>& connections;
    std::string id;
    std::shared_ptr<ControlConnection> connection;
    bool active = true;
    void detach() {
        if (!active) {
            return;
        }
        active = false;
        if (connection) {
            connection->setAbortTransport({});
        }
        if (const auto it = connections.find(id); it != connections.end() && it->second == connection) {
            it->second->close();
            connections.erase(it);
        }
        if (connection) {
            connection->notifyRetired();
        }
    }
    ~ConnectionLease() { detach(); }
};
std::string_view agentErrorName(std::string_view code) {
    if (code == "desktop_failed" || code == "desktop_exit_timeout" || code == "desktop_unavailable" || code == "capability_unavailable") {
        return code;
    }
    return "unknown";
}
template <typename Connection>
ruvia::task<void> writeControl(Connection& socket, ControlConnection& connection, ruvia::task_group& scope, std::string_view& closeReason) {
    try {
        while (!scope.stop_requested()) {
            auto bytes = co_await connection.receive(scope.token());
            if (scope.stop_requested()) {
                break;
            }
            if (!bytes || !connection.ready) {
                if (closeReason == "peer_closed") {
                    closeReason = connection.ready ? "queue_closed" : "server_closed";
                }
                socket.abort();
                break;
            }
            co_await socket.binary(std::move(*bytes));
        }
    } catch (const std::exception&) {
        if (closeReason == "peer_closed") {
            closeReason = "write_failed";
        }
        connection.close();
        socket.abort();
    }
}
template <typename Context, typename Connection>
ruvia::task<void> watchControl(Context& context, Connection& socket, ruvia::task_group& scope, std::chrono::steady_clock::time_point& deadline, std::string_view& closeReason) {
    while (true) {
        const auto target = deadline;
        const auto now = std::chrono::steady_clock::now();
        if (now >= target) {
            if (closeReason == "peer_closed") {
                closeReason = "heartbeat_timeout";
            }
            socket.abort();
            co_return;
        }
        if (co_await ruvia::sleep_for(context.worker(), target - now, scope.token()) != ruvia::sleep_status::elapsed) {
            co_return;
        }
    }
}
template <typename Context, typename Connection>
ruvia::task<void> exchangeControl(Context& context, Connection& socket, const DeviceIdentity& device, ControlConnection& connection, std::chrono::steady_clock::time_point& deadline, std::string_view& closeReason) {
    auto message = co_await socket.read();
    if (!message || !message->is_binary() || message->text().size() > protocol::kMaximumControlBytes) {
        co_return;
    }
    const auto hello = protocol::decodeMessage(message->text());
    if (!hello || !hello->has_hello() || hello->hello().device_id() != device.id || !hello->session_id().empty() || !hello->channel_id().empty()) {
        co_return;
    }
    auto& runtime = context.template worker_state<ServerRuntime>();
    const auto platform = std::string(protocol::normalizePlatform(hello->hello().capabilities().platform()));
    if (!(co_await runtime.devices.capabilities(ruvia::db(context), device, hello->hello().capabilities().SerializeAsString(), hello->hello().agent_version(), platform))) {
        co_return;
    }
    co_await runtime.sessions.disconnectDevice(ruvia::db(context), device);
    std::uint64_t received = hello->sequence();
    wire::Envelope welcome;
    welcome.set_protocol_version(protocol::kVersion);
    welcome.set_sequence(1);
    welcome.mutable_welcome()->set_heartbeat_seconds(15);
    welcome.mutable_welcome()->set_agent_logs(true);
    auto output = protocol::encodeMessageValidated(welcome);
    if (!output) {
        co_return;
    }
    co_await socket.binary(std::move(*output));
    connection.capabilities = hello->hello().capabilities();
    connection.agentVersion = hello->hello().agent_version();
    connection.platform = platform;
    log::info("agent_connected device_id={} version={}", device.id, protocol::updateVersion(connection.agentVersion) ? connection.agentVersion : "unknown");
    connection.ready = true;
    publishClusterStatus(runtime, "o:" + device.id);
    deadline = std::chrono::steady_clock::now() + kControlLivenessTimeout;
    auto logWindow = std::chrono::steady_clock::now();
    unsigned logBatches = 0;
    while ((message = co_await socket.read())) {
        if (!message->is_binary() || message->text().size() > protocol::kMaximumControlBytes) {
            closeReason = "invalid_control_message";
            break;
        }
        const auto incoming = protocol::decodeMessage(message->text());
        if (!incoming || incoming->sequence() <= received || !incoming->channel_id().empty()) {
            closeReason = "invalid_control_message";
            break;
        }
        received = incoming->sequence();
        deadline = std::chrono::steady_clock::now() + kControlLivenessTimeout;
        if (incoming->has_agent_update_result()) {
            const auto& result = incoming->agent_update_result();
            const auto receipt = co_await runtime.updates.record(ruvia::db(context), device, connection.agentVersion, result);
            if (receipt == UpdateReceipt::kAcknowledge) {
                wire::Envelope ack;
                ack.mutable_agent_update_ack()->set_operation_id(result.operation_id());
                if (!connection.enqueue(std::move(ack))) {
                    closeReason = "queue_closed";
                    break;
                }
            } else if (receipt == UpdateReceipt::kRejected) {
                log::warn("agent_update_result_rejected device_id={}", device.id);
            }
            continue;
        }
        if (incoming->has_file_transfer_rejected()) {
            (void)runtime.shared->fileTransfers.reject(incoming->file_transfer_rejected(), device.id);
            continue;
        }
        if (incoming->has_agent_logs()) {
            const auto now = std::chrono::steady_clock::now();
            if (now - logWindow >= std::chrono::seconds(1)) {
                logWindow = now;
                logBatches = 0;
            }
            if (++logBatches > 4) {
                closeReason = "agent_log_rate_exceeded";
                break;
            }
            const auto& batch = incoming->agent_logs();
            for (const auto& entry : batch.entries()) {
                // Identity comes from authenticated transport, never from uploaded log data.
                log::info("agent_log device_id={} runtime_id={} event_sequence={} agent_unix_ms={} event={} session_id={} exit_code={} forced_exit={} fault_stage={} fault_code={} windows_session={} worker_pid={}",
                          device.id, batch.runtime_id(), entry.sequence(), entry.unix_milliseconds(), wire::AgentLog_Event_Name(entry.event()), entry.session_id(), entry.exit_code(), entry.forced_exit(),
                          entry.has_desktop_fault() ? wire::DesktopFault_Stage_Name(entry.desktop_fault().stage()) : "none",
                          entry.has_desktop_fault() ? wire::DesktopFault_Code_Name(entry.desktop_fault().code()) : "none",
                          entry.desktop_fault().windows_session_id(), entry.desktop_fault().process_id());
            }
            if (batch.dropped()) {
                log::warn("agent_log_dropped device_id={} runtime_id={} count={}", device.id, batch.runtime_id(), batch.dropped());
            }
            wire::Envelope response;
            response.mutable_agent_log_ack()->set_sequence(batch.entries().rbegin()->sequence());
            if (!connection.enqueue(std::move(response))) {
                closeReason = "queue_closed";
                break;
            }
            continue;
        }
        if (incoming->has_windows_login_result()) {
            if (!connection.windowsLoginReply(incoming->windows_login_result())) {
                break;
            }
            continue;
        }
        if (incoming->has_file_list_result()) {
            if (!connection.fileListReply(incoming->file_list_result())) {
                break;
            }
            continue;
        }
        if (incoming->has_file_stat_result()) {
            if (!connection.fileStatReply(incoming->file_stat_result())) {
                break;
            }
            continue;
        }
        if (incoming->has_exec_command_result()) {
            if (!connection.execCommandReply(incoming->exec_command_result())) {
                break;
            }
            continue;
        }
        if (incoming->has_desktop_action_result()) {
            if (!connection.desktopActionReply(incoming->desktop_action_result())) {
                break;
            }
            continue;
        }
        if (incoming->has_windows_restart_result()) {
            const auto result = incoming->windows_restart_result();
            if (!connection.windowsRestartReply(result)) {
                break;
            }
            (void)co_await runtime.devices.applyRestartResult(ruvia::db(context), device, result);
            continue;
        }
        if (incoming->has_session_error() || incoming->has_session_close()) {
            const bool failed = incoming->has_session_error();
            const auto code = failed ? agentErrorName(incoming->session_error().code()) : std::string_view("agent_closed");
            if (!(co_await runtime.sessions.closeForDevice(ruvia::db(context), device, incoming->session_id(), failed ? SessionEnd::kFailure : SessionEnd::kAgentClosed))) {
                closeReason = "invalid_session_event";
                break;
            }
            log::info("desktop_agent_event session_id={} device_id={} outcome={} code={}", incoming->session_id(), device.id, failed ? "failed" : "closed", code);
            continue;
        }
        if (!incoming->has_heartbeat() || !incoming->session_id().empty()) {
            closeReason = "invalid_control_message";
            break;
        }
        if (!(co_await runtime.devices.heartbeat(ruvia::db(context), device))) {
            closeReason = "heartbeat_rejected";
            break;
        }
        wire::Envelope response;
        response.mutable_heartbeat()->set_monotonic_milliseconds(incoming->heartbeat().monotonic_milliseconds());
        if (!connection.enqueue(std::move(response))) {
            closeReason = "queue_closed";
            break;
        }
        deadline = std::chrono::steady_clock::now() + kControlLivenessTimeout;
    }
}
} // namespace
template <typename Context, typename Connection>
ruvia::task<void> runControlConnection(Context& context, Connection& socket, const DeviceIdentity& device) {
    auto& runtime = context.template worker_state<ServerRuntime>();
    auto& connections = runtime.live->controlConnections;
    const auto connection = std::make_shared<ControlConnection>(context.worker());
    if (const auto existing = connections.find(device.id); existing != connections.end()) {
        auto previous = existing->second;
        if (!(co_await previous->supersedeAndWait(std::chrono::seconds(5)))) {
            socket.abort();
            co_return;
        }
    }
    if (!connections.emplace(device.id, connection).second) {
        socket.abort();
        co_return;
    }
    ConnectionLease lease{connections, device.id, connection};
    connection->setAbortTransport([&socket] { socket.abort(); });
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    const auto started = std::chrono::steady_clock::now();
    std::string_view closeReason = "peer_closed";
    std::vector<std::string> dispatchedRestarts;
    co_await runTaskGroup(
        context.worker(),
        [&](ruvia::task_group& scope) -> ruvia::task<void> {
            scope.spawn(watchControl(context, socket, scope, deadline, closeReason));
            scope.spawn(writeControl(socket, *connection, scope, closeReason));
            try {
                co_await exchangeControl(context, socket, device, *connection, deadline, closeReason);
            } catch (const std::exception&) {
                if (closeReason == "peer_closed") {
                    closeReason = "read_or_storage_failed";
                }
            }
            dispatchedRestarts = connection->restartOperations();
        },
        [&] {
            connection->close();
            socket.abort();
        });
    connection->setAbortTransport({});
    if (connection->superseded()) {
        closeReason = "superseded";
    }
    log::info("agent_control_end device_id={} reason={} transport={} duration_ms={}", device.id, closeReason, nativeCloseCauseName(socket.closeCause.load()),
              std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count());
    // Complete DB cleanup while retaining the closed controlConnections slot so a
    // fast reconnect cannot open new sessions before disconnectDevice() runs.
    for (const auto& operationId : dispatchedRestarts) {
        wire::WindowsRestartResult unknown;
        unknown.set_operation_id(operationId);
        unknown.set_status(wire::WindowsRestartResult::UNKNOWN);
        try {
            (void)co_await runtime.devices.applyRestartResult(ruvia::db(context), device, unknown);
        } catch (const std::exception&) { /* Pending operations expire conservatively if storage is unavailable. */
        }
    }
    try {
        co_await runtime.sessions.disconnectDevice(ruvia::db(context), device);
    } catch (const std::exception&) { /* Recovery on the next HELLO or gateway restart closes stale database sessions. */
    }
    lease.detach();
    publishClusterStatus(runtime, "o:" + device.id);
}
} // namespace ultraterimal::server
