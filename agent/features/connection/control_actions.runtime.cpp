#include "control_actions.runtime.h"

#include <chrono>
#include <exception>
#include <functional>
#include <optional>
#include <stdexcept>
#include <utility>

#include <ruvia/asio_bridge.h>
#include <ruvia/blocking_pool.h>

#include "features/file/file.runtime.h"
#include "platform/platform.transport.h"
#ifdef _WIN32
#include "features/desktop/tool.runtime.h"
#include "platform/windows/windows_login.transport.h"
#endif

namespace ultraterimal::agent {
namespace {
template <typename Work, typename Build>
asio::awaitable<std::optional<wire::Envelope>> executeRpc(ruvia::worker_ref worker, ruvia::stop_token token, Work work, Build build) {
    auto operation = ruvia::run_blocking_joined(worker, std::move(work), {.stop_token_ = std::move(token)});
    auto result = co_await ruvia::as_awaitable(std::move(operation));
    if (result.status() == ruvia::blocking_status::queue_full) {
        co_return std::nullopt;
    }
    wire::Envelope response;
    *std::invoke(build, response) = std::move(result).take_value();
    co_return response;
}
} // namespace

template <typename Work, typename Build, typename Error>
void ControlActions::blocking(ControlTask kind, Work work, Build build, Error error) {
    const auto start = [&] {
        return executeRpc(tasks.owner().worker(), tasks.token(), std::move(work), build);
    };
    const auto complete = [this, build, error](std::exception_ptr failure, std::optional<wire::Envelope> response) {
        if (!response) {
            error(*std::invoke(build, response.emplace()), !failure);
        }
        replies.enqueue(std::move(*response));
    };
    if (!tasks.spawn(kind, tasks.owner(), start, complete)) {
        complete(nullptr, std::nullopt);
    }
}

void ControlActions::transfer(wire::FileTransferStart& request) {
    const auto target = tasks.nextLoop();
    const auto start = [&] { return runFileTransfer(target, config, std::move(request), tasks.token()); };
    const auto reject = [this](std::string id, wire::FileTransferRejected::Reason reason) {
        if (!tasks.token().stop_requested()) {
            wire::Envelope response;
            auto* rejected = response.mutable_file_transfer_rejected();
            rejected->set_transfer_id(std::move(id));
            rejected->set_reason(reason);
            replies.enqueue(std::move(response));
        }
    };
    auto complete = [reject, id = request.transfer_id()](std::exception_ptr failure, std::optional<wire::FileTransferRejected::Reason> reason) mutable {
        if (failure || reason) {
            reject(std::move(id), reason.value_or(wire::FileTransferRejected::SETUP_FAILED));
        }
    };
    if (!tasks.spawn(ControlTask::kBlocking, target, start, std::move(complete))) {
        reject(std::move(*request.mutable_transfer_id()), wire::FileTransferRejected::BUSY);
    }
}

void ControlActions::desktop(wire::DesktopActionRequest& request) {
    const auto respond = [this, id = request.request_id()](wire::DesktopToolErrorCode error) {
        wire::Envelope response;
        auto* result = response.mutable_desktop_action_result();
        result->set_request_id(id);
        result->set_error(error);
        replies.enqueue(std::move(response));
    };
#ifdef _WIN32
    if (executable.empty()) {
        respond(wire::DESKTOP_TOOL_ERROR_UNAVAILABLE);
        return;
    }
    const auto target = tasks.nextLoop();
    const auto start = [&] { return runDesktopAction(target, executable, std::move(request), tasks.token()); };
    const auto complete = [this, respond](std::exception_ptr failure, wire::DesktopActionResult result) {
        if (failure) {
            respond(wire::DESKTOP_TOOL_ERROR_UNAVAILABLE);
            return;
        }
        wire::Envelope response;
        *response.mutable_desktop_action_result() = std::move(result);
        replies.enqueue(std::move(response));
    };
    if (!tasks.spawn(ControlTask::kBlocking, target, start, complete)) {
        respond(wire::DESKTOP_TOOL_ERROR_BUSY);
    }
#else
    respond(wire::DESKTOP_TOOL_ERROR_UNSUPPORTED);
#endif
}

void ControlActions::snapshot(wire::DesktopSnapshotStart& request) {
#ifdef _WIN32
    const auto target = tasks.nextLoop();
    std::optional<wire::DesktopToolErrorCode> error;
    if (executable.empty() || !tasks.available(ControlTask::kBlocking)) {
        error = executable.empty() ? wire::DESKTOP_TOOL_ERROR_UNAVAILABLE : wire::DESKTOP_TOOL_ERROR_BUSY;
    }
    const auto start = [&] { return runDesktopSnapshot(target, config, executable, std::move(request), tasks.token(), error); };
    if (!tasks.spawn(error ? ControlTask::kAsync : ControlTask::kBlocking, target, start, [](std::exception_ptr) {})) {
        throw std::runtime_error("Desktop snapshot rejection capacity reached");
    }
#else
    (void)request;
#endif
}

bool ControlActions::handle(wire::Envelope& message) {
    switch (message.body_case()) {
    case wire::Envelope::kFileTransferStart:
        transfer(*message.mutable_file_transfer_start());
        break;
    case wire::Envelope::kFileListRequest: {
        const auto id = message.file_list_request().request_id();
        blocking(ControlTask::kBlocking, [request = std::move(*message.mutable_file_list_request())] { return listPlatformFiles(request); }, &wire::Envelope::mutable_file_list_result, [id](wire::FileListResult& result, bool limited) {
                     result.set_request_id(id);
                     result.set_error(limited ? wire::FILE_ERROR_BUSY : wire::FILE_ERROR_IO_FAILED); });
        break;
    }
    case wire::Envelope::kFileStatRequest: {
        const auto id = message.file_stat_request().request_id();
        blocking(ControlTask::kBlocking, [request = std::move(*message.mutable_file_stat_request())] { return statPlatformFile(request); }, &wire::Envelope::mutable_file_stat_result, [id](wire::FileStatResult& result, bool limited) {
                     result.set_request_id(id);
                     result.set_error(limited ? wire::FILE_ERROR_BUSY : wire::FILE_ERROR_IO_FAILED); });
        break;
    }
    case wire::Envelope::kExecCommandRequest: {
        const auto id = message.exec_command_request().request_id();
        blocking(ControlTask::kExec, [request = std::move(*message.mutable_exec_command_request()), token = tasks.token()] { return runPlatformExec(request, token); }, &wire::Envelope::mutable_exec_command_result, [id](wire::ExecCommandResult& result, bool limited) {
                     result.set_request_id(id);
                     result.set_error(limited ? wire::EXEC_ERROR_CANCELLED : wire::EXEC_ERROR_SPAWN_FAILED);
                     result.set_exit_code(-1); });
        break;
    }
    case wire::Envelope::kWindowsLoginRequest: {
        const auto id = message.windows_login_request().request_id();
#ifdef _WIN32
        blocking(ControlTask::kBlocking, [file = config.credentialFile.parent_path() / "windows_login.credential", request = std::move(*message.mutable_windows_login_request())]() mutable { return windowsLoginSettings(file, std::move(request)); }, &wire::Envelope::mutable_windows_login_result, [id](wire::WindowsLoginResult& result, bool) { result.set_request_id(id); });
#else
        wire::Envelope response;
        response.mutable_windows_login_result()->set_request_id(id);
        replies.enqueue(std::move(response));
#endif
        break;
    }
    case wire::Envelope::kWindowsRestartRequest: {
        if (!message.session_id().empty() || !message.channel_id().empty()) {
            throw std::runtime_error("Restart request is not permitted on a session channel");
        }
        const auto id = message.windows_restart_request().operation_id();
        blocking(ControlTask::kBlocking, [device = config.deviceId, request = std::move(*message.mutable_windows_restart_request())] {
                     const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
                     return handleSystemRestart(device, request, nativeSystemRestartPlatform(), static_cast<std::uint64_t>(now)); }, &wire::Envelope::mutable_windows_restart_result, [id](wire::WindowsRestartResult& result, bool) {
                     result.set_operation_id(id);
                     result.set_status(wire::WindowsRestartResult::FAILED); });
        break;
    }
    case wire::Envelope::kDesktopActionRequest:
        desktop(*message.mutable_desktop_action_request());
        break;
    case wire::Envelope::kDesktopSnapshotStart:
        snapshot(*message.mutable_desktop_snapshot_start());
        break;
    default:
        return false;
    }
    return true;
}
} // namespace ultraterimal::agent
