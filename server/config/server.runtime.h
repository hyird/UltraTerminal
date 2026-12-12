#pragma once
#include <atomic>
#include <chrono>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <ruvia/app.h>
#include <ruvia/one_shot.h>
#include <ruvia/task.h>

#include "features/control/control.runtime.h"
#include "features/desktop/desktop.runtime.h"
#include "features/file/file.runtime.h"
#include "features/mcp/snapshot.runtime.h"
#include "features/status/status.runtime.h"
#include "features/terminal/terminal.runtime.h"
#include "modules/devices/device.service.h"
#include "modules/devices/update.service.h"
#include "modules/identity/identity.service.h"
#include "modules/sessions/session.service.h"
#include "modules/telegram/telegram.service.h"
#include "modules/tokens/token.service.h"
#include "server.config.h"

namespace ultraterimal::server {
struct ServerSharedState {
    std::shared_ptr<DesktopBudget> desktopBudget = std::make_shared<DesktopBudget>(256 * 1024 * 1024);
    std::shared_ptr<std::atomic_bool> telegramConfiguring = std::make_shared<std::atomic_bool>(false);
    std::shared_ptr<FileTransferHub> fileTransfers = std::make_shared<FileTransferHub>();
    std::shared_ptr<DesktopSnapshotHub> desktopSnapshots = std::make_shared<DesktopSnapshotHub>();
    std::shared_ptr<std::atomic<std::size_t>> statusSubscribers = std::make_shared<std::atomic<std::size_t>>(0);
};
struct ServerRuntime {
    ServerConfig config;
    std::shared_ptr<ServerSharedState> shared;
    IdentityService identities;
    DeviceService devices;
    SessionService sessions;
    TelegramService telegram;
    TokenService tokens;
    StatusHub status;
    // Reserve the device during handshake; only a validated HELLO makes it ready.
    std::unordered_map<std::string, std::shared_ptr<ControlConnection>> controlConnections;
    std::unordered_map<std::string, std::shared_ptr<DesktopSession>> desktopSessions;
    std::unordered_map<std::string, std::shared_ptr<TerminalSession>> terminalSessions;

    explicit ServerRuntime(ServerConfig value, std::shared_ptr<ServerSharedState> sharedState = std::make_shared<ServerSharedState>())
        : config(std::move(value)),
          shared(sharedState ? std::move(sharedState) : std::make_shared<ServerSharedState>()),
          identities(config.securityKey),
          sessions(config.securityKey),
          telegram(config.securityKey) {}
};

struct DeviceOnlineState {
    bool online = false;
    std::string agentVersion;
    std::string platform = "windows-x64";
    bool captureAvailable = false;
    bool terminalAvailable = false;
    bool windowsLoginAvailable = false;
    bool execCommandAvailable = false;
    bool desktopAutomationAvailable = false;
    bool fileTransferAvailable = false;
};
struct DeviceSessionCapabilities {
    bool inputSupported = false;
    bool requestedSupported = false;
};
enum class DeviceUpdateDispatch { kOffline,
                                  kCurrent,
                                  kRequested,
                                  kBusy };
struct DeviceUpdateResult {
    DeviceUpdateDispatch status = DeviceUpdateDispatch::kOffline;
    std::string version;
};
struct DeviceRestartCapability {
    bool ready = false;
    std::uint64_t bootTimeUnixSeconds = 0;
};

template <typename T>
struct WorkerRpcOutcome {
    using Storage = std::conditional_t<std::is_void_v<T>, std::monostate, std::optional<T>>;
    [[no_unique_address]] Storage value{};
    std::exception_ptr failure;
    bool aborted = false;
};

template <typename T>
class WorkerRpcGuard {
  public:
    explicit WorkerRpcGuard(ruvia::one_shot_completion<WorkerRpcOutcome<T>> completion) noexcept
        : completion_(std::move(completion)) {}
    WorkerRpcGuard(const WorkerRpcGuard&) = delete;
    WorkerRpcGuard& operator=(const WorkerRpcGuard&) = delete;
    WorkerRpcGuard(WorkerRpcGuard&&) noexcept = default;
    WorkerRpcGuard& operator=(WorkerRpcGuard&&) = delete;
    ~WorkerRpcGuard() {
        if (completion_.valid()) {
            WorkerRpcOutcome<T> aborted;
            aborted.aborted = true;
            (void)completion_.complete(std::move(aborted));
        }
    }
    bool answer(WorkerRpcOutcome<T> outcome) {
        auto target = std::move(completion_);
        return target.complete(std::move(outcome)).accepted();
    }

  private:
    ruvia::one_shot_completion<WorkerRpcOutcome<T>> completion_;
};

ruvia::web_worker_ref resolveWebWorker(std::string_view key);

template <typename T, typename Fn>
ruvia::task<std::optional<T>> callOnWebWorker(const ruvia::worker_ref& caller, ServerRuntime& local, const ruvia::web_worker_ref& target, Fn&& fn) {
    if (!target.valid() || target.is_current()) {
        co_return fn(local);
    }
    auto [completion, receiver] = ruvia::make_one_shot<WorkerRpcOutcome<T>>(caller);
    const auto posted = target.post([guard = WorkerRpcGuard<T>(std::move(completion)), call = std::forward<Fn>(fn)](ruvia::web_worker_context& ctx) mutable -> ruvia::task<void> {
        WorkerRpcOutcome<T> out;
        try {
            out.value.emplace(call(ctx.worker_state<ServerRuntime>()));
        } catch (...) {
            out.failure = std::current_exception();
        }
        guard.answer(std::move(out));
        co_return;
    });
    if (!posted.accepted()) {
        co_return std::nullopt;
    }
    auto waited = co_await receiver.wait();
    if (!waited.has_value()) {
        co_return std::nullopt;
    }
    auto outcome = std::move(waited).take_value();
    if (outcome.failure) {
        std::rethrow_exception(outcome.failure);
    }
    if (outcome.aborted) {
        co_return std::nullopt;
    }
    co_return std::move(*outcome.value);
}

template <typename T, typename Fn>
ruvia::task<std::optional<T>> callAsyncOnWebWorker(const ruvia::worker_ref& caller, ServerRuntime& local, const ruvia::web_worker_ref& target, Fn&& fn) {
    if (!target.valid() || target.is_current()) {
        co_return co_await fn(local);
    }
    auto [completion, receiver] = ruvia::make_one_shot<WorkerRpcOutcome<std::optional<T>>>(caller);
    const auto posted = target.post([guard = WorkerRpcGuard<std::optional<T>>(std::move(completion)), call = std::forward<Fn>(fn)](ruvia::web_worker_context& ctx) mutable -> ruvia::task<void> {
        WorkerRpcOutcome<std::optional<T>> out;
        try {
            out.value.emplace(co_await call(ctx.worker_state<ServerRuntime>()));
        } catch (...) {
            out.failure = std::current_exception();
        }
        guard.answer(std::move(out));
        co_return;
    });
    if (!posted.accepted()) {
        co_return std::nullopt;
    }
    auto waited = co_await receiver.wait();
    if (!waited.has_value()) {
        co_return std::nullopt;
    }
    auto outcome = std::move(waited).take_value();
    if (outcome.failure) {
        std::rethrow_exception(outcome.failure);
    }
    if (outcome.aborted || !outcome.value) {
        co_return std::nullopt;
    }
    co_return std::move(*outcome.value);
}

template <typename Session, typename Endpoint, typename AttachFn, typename RollbackFn>
ruvia::task<std::optional<std::tuple<std::shared_ptr<Session>, std::shared_ptr<Endpoint>, bool>>>
attachSessionOnWebWorker(const ruvia::worker_ref& caller, ServerRuntime& local, const ruvia::web_worker_ref& target, AttachFn&& attachFn, RollbackFn&& rollbackFn) {
    if (!target.valid() || target.is_current()) {
        co_return attachFn(local, caller);
    }
    using Attached = std::tuple<std::shared_ptr<Session>, std::shared_ptr<Endpoint>, bool>;
    auto [completion, receiver] = ruvia::make_one_shot<WorkerRpcOutcome<Attached>>(caller);
    const auto posted = target.post([guard = WorkerRpcGuard<Attached>(std::move(completion)), attach = std::forward<AttachFn>(attachFn), rollback = std::forward<RollbackFn>(rollbackFn)](ruvia::web_worker_context& ctx) mutable -> ruvia::task<void> {
        WorkerRpcOutcome<Attached> out;
        std::shared_ptr<Session> createdSession;
        bool createdOwner = false;
        try {
            auto attached = attach(ctx.worker_state<ServerRuntime>(), ctx.worker());
            createdSession = std::get<0>(attached);
            createdOwner = std::get<2>(attached);
            out.value.emplace(std::move(attached));
        } catch (...) {
            out.failure = std::current_exception();
        }
        if (!guard.answer(std::move(out)) && createdOwner && createdSession) {
            rollback(ctx.worker_state<ServerRuntime>(), createdSession);
        }
        co_return;
    });
    if (!posted.accepted()) {
        co_return std::nullopt;
    }
    // Wait without a request stop_token because attach() is synchronous in-memory
    // map work; cancelling wait() before receiver destruction would race with
    // guard.answer() and orphan an owned session entry.
    auto waited = co_await receiver.wait();
    if (!waited.has_value()) {
        co_return std::nullopt;
    }
    auto outcome = std::move(waited).take_value();
    if (outcome.failure) {
        std::rethrow_exception(outcome.failure);
    }
    if (outcome.aborted || !outcome.value) {
        co_return std::nullopt;
    }
    co_return std::move(*outcome.value);
}

template <typename Fn>
void postToWebWorker(const ruvia::web_worker_ref& target, ServerRuntime& local, Fn&& fn) {
    if (!target.valid() || target.is_current()) {
        fn(local);
        return;
    }
    (void)target.post([call = std::forward<Fn>(fn)](ruvia::web_worker_context& ctx) mutable -> ruvia::task<void> {
        call(ctx.worker_state<ServerRuntime>());
        co_return;
    });
}

void publishClusterStatus(ServerRuntime& local, const std::string& event);
ruvia::task<DeviceOnlineState> queryDeviceOnlineState(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId);
ruvia::task<std::unordered_map<std::string, DeviceOnlineState>> queryDeviceOnlineStates(const ruvia::worker_ref& caller, ServerRuntime& local, const std::vector<std::string>& deviceIds);
void closeDeviceControl(ServerRuntime& local, const std::string& deviceId);
void sendDeviceSessionClose(ServerRuntime& local, const std::string& deviceId, const std::string& sessionId, std::string reason);
ruvia::task<DeviceUpdateResult> dispatchDeviceUpdate(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, const std::string& userId, const AgentRelease& release);
ruvia::task<std::optional<wire::WindowsLoginResult>> requestDeviceWindowsLogin(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::WindowsLoginRequest request);
ruvia::task<std::optional<wire::FileListResult>> requestDeviceFileList(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::FileListRequest request);
ruvia::task<std::optional<wire::FileStatResult>> requestDeviceFileStat(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::FileStatRequest request);
ruvia::task<bool> dispatchDeviceFileTransfer(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::FileTransferStart request);
ruvia::task<std::optional<wire::ExecCommandResult>> requestDeviceExecCommand(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::ExecCommandRequest request);
ruvia::task<std::optional<wire::DesktopActionResult>> requestDeviceDesktopAction(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::DesktopActionRequest request);
ruvia::task<bool> dispatchDeviceDesktopSnapshot(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::DesktopSnapshotStart request);
ruvia::task<DeviceRestartCapability> queryDeviceRestartCapability(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId);
ruvia::task<bool> enqueueDeviceRestart(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::WindowsRestartRequest request);
ruvia::task<DeviceSessionCapabilities> queryDeviceSessionCapabilities(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::SessionKind kind, bool writeControl, std::uint32_t inputContract);
ruvia::task<bool> dispatchSessionOpen(const ruvia::worker_ref& caller, ServerRuntime& local, const std::string& deviceId, wire::Envelope openCommand, const std::vector<std::string>& preemptedSessions);
void closeDesktopSession(ServerRuntime& local, const std::string& sessionId, DesktopCloseReason reason, DesktopCloseOrigin origin = DesktopCloseOrigin::kServer);
void closeTerminalSession(ServerRuntime& local, const std::string& sessionId, TerminalCloseReason reason = TerminalCloseReason::kServerStopped);
} // namespace ultraterimal::server
