#include "control.runtime.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <utility>

namespace ultraterimal::server {
ControlConnection::ControlConnection(ruvia::worker_ref worker) : worker_(worker), queue_(ruvia::make_channel<std::string>(std::move(worker), {.capacity_ = 32})) {}
ruvia::task<std::optional<wire::WindowsLoginResult>> ControlConnection::windowsLogin(wire::WindowsLoginRequest request) {
    if (!ready || !capabilities.windows_login_settings() || loginPending_ || loginRequest_ == std::numeric_limits<std::uint64_t>::max()) {
        co_return std::nullopt;
    }
    auto [completion, receiver] = ruvia::make_one_shot<wire::WindowsLoginResult>(worker_);
    loginPending_ = completion;
    struct Pending {
        std::optional<ruvia::one_shot_completion<wire::WindowsLoginResult>>& value;
        ~Pending() { value.reset(); }
    } pending{loginPending_};
    request.set_request_id(++loginRequest_);
    wire::Envelope envelope;
    envelope.mutable_windows_login_request()->Swap(&request);
    if (!enqueue(std::move(envelope))) {
        co_return std::nullopt;
    }
    auto result = co_await receiver.wait({.timeout_ = std::chrono::seconds(5)});
    if (!result.has_value()) {
        co_return std::nullopt;
    }
    co_return std::move(result).take_value();
}
bool ControlConnection::windowsLoginReply(const wire::WindowsLoginResult& result) {
    if (!result.request_id() || result.request_id() > loginRequest_) {
        return false;
    }
    if (loginPending_ && result.request_id() == loginRequest_) {
        (void)loginPending_->complete(result);
    }
    return true;
}
bool ControlConnection::enqueueRestart(wire::WindowsRestartRequest request) {
    if (!ready || !capabilities.system_restart() || request.operation_id().empty() || sentRestartOperations_.size() >= 128 ||
        std::find(sentRestartOperations_.begin(), sentRestartOperations_.end(), request.operation_id()) != sentRestartOperations_.end()) {
        return false;
    }
    // Reserve history before queue acceptance, so allocation failure cannot leave an
    // accepted command without a correlation record. Roll back only on definite reject.
    sentRestartOperations_.push_back(request.operation_id());
    try {
        wire::Envelope envelope;
        envelope.mutable_windows_restart_request()->Swap(&request);
        if (!enqueue(std::move(envelope))) {
            sentRestartOperations_.pop_back();
            return false;
        }
    } catch (...) {
        sentRestartOperations_.pop_back();
        return false;
    }
    return true;
}
bool ControlConnection::windowsRestartReply(const wire::WindowsRestartResult& result) {
    if (result.operation_id().empty() || !wire::WindowsRestartResult_Status_IsValid(result.status()) || result.status() == wire::WindowsRestartResult::UNSPECIFIED) {
        return false;
    }
    // Late and repeated results remain valid only while the operation is in this
    // authenticated connection's bounded dispatch history.
    return std::find(sentRestartOperations_.begin(), sentRestartOperations_.end(), result.operation_id()) != sentRestartOperations_.end();
}
std::vector<std::string> ControlConnection::restartOperations() const {
    return {sentRestartOperations_.begin(), sentRestartOperations_.end()};
}
ruvia::task<std::optional<wire::FileListResult>> ControlConnection::fileList(wire::FileListRequest request) {
    if (!ready || !capabilities.file_transfer()) {
        co_return std::nullopt;
    }
    co_return co_await fileListPending_.send(*this, 16, std::chrono::seconds(10), [&](std::uint64_t id) {
        request.set_request_id(id);
        wire::Envelope envelope;
        envelope.mutable_file_list_request()->Swap(&request);
        return envelope;
    });
}
bool ControlConnection::fileListReply(const wire::FileListResult& result) {
    return fileListPending_.reply(result.request_id(), result);
}
ruvia::task<std::optional<wire::FileStatResult>> ControlConnection::fileStat(wire::FileStatRequest request) {
    if (!ready || !capabilities.file_transfer()) {
        co_return std::nullopt;
    }
    co_return co_await fileStatPending_.send(*this, 16, std::chrono::seconds(10), [&](std::uint64_t id) {
        request.set_request_id(id);
        wire::Envelope envelope;
        envelope.mutable_file_stat_request()->Swap(&request);
        return envelope;
    });
}
bool ControlConnection::fileStatReply(const wire::FileStatResult& result) {
    return fileStatPending_.reply(result.request_id(), result);
}
bool ControlConnection::enqueueFileTransfer(wire::FileTransferStart request) {
    if (!ready || !capabilities.file_transfer()) {
        return false;
    }
    wire::Envelope envelope;
    envelope.mutable_file_transfer_start()->Swap(&request);
    return enqueue(std::move(envelope));
}
ruvia::task<std::optional<wire::ExecCommandResult>> ControlConnection::execCommand(wire::ExecCommandRequest request) {
    if (!ready || !capabilities.exec_command()) {
        co_return std::nullopt;
    }
    const std::uint32_t waitMs = (request.timeout_ms() ? request.timeout_ms() : protocol::kDefaultExecTimeoutMs) + 5000;
    co_return co_await execPending_.send(*this, 8, std::chrono::milliseconds(waitMs), [&](std::uint64_t id) {
        request.set_request_id(id);
        wire::Envelope envelope;
        envelope.mutable_exec_command_request()->Swap(&request);
        return envelope;
    });
}
bool ControlConnection::execCommandReply(const wire::ExecCommandResult& result) {
    return execPending_.reply(result.request_id(), result);
}
ruvia::task<std::optional<wire::DesktopActionResult>> ControlConnection::desktopAction(wire::DesktopActionRequest request) {
    if (!ready || !capabilities.desktop_automation()) {
        co_return std::nullopt;
    }
    co_return co_await desktopActionPending_.send(*this, 4, std::chrono::seconds(15), [&](std::uint64_t id) {
        request.set_request_id(id);
        wire::Envelope envelope;
        envelope.mutable_desktop_action_request()->Swap(&request);
        return envelope;
    });
}
bool ControlConnection::desktopActionReply(const wire::DesktopActionResult& result) {
    return desktopActionPending_.reply(result.request_id(), result);
}
bool ControlConnection::enqueueDesktopSnapshot(wire::DesktopSnapshotStart request) {
    if (!ready || !capabilities.desktop_automation()) {
        return false;
    }
    wire::Envelope envelope;
    envelope.mutable_desktop_snapshot_start()->Swap(&request);
    return enqueue(std::move(envelope));
}
bool ControlConnection::enqueue(wire::Envelope message) {
    if (!ready || sequence_ == std::numeric_limits<std::uint64_t>::max()) {
        return false;
    }
    message.set_protocol_version(protocol::kVersion);
    message.set_sequence(sequence_ + 1);
    auto bytes = protocol::encodeMessage(message);
    if (!bytes || bytes->size() > protocol::kMaximumControlBytes || queuedBytes_ + bytes->size() > 256 * 1024) {
        return false;
    }
    const auto size = bytes->size();
    if (!queue_.first.send(std::move(*bytes)).accepted()) {
        return false;
    }
    queuedBytes_ += size;
    ++sequence_;
    return true;
}
ruvia::task<std::optional<std::string>> ControlConnection::receive(ruvia::stop_token stop) {
    auto result = co_await queue_.second.receive({.stop_token_ = std::move(stop)});
    if (!result.has_value()) {
        co_return std::nullopt;
    }
    auto bytes = std::move(result).take_value();
    queuedBytes_ -= bytes.size();
    co_return bytes;
}
void ControlConnection::close() {
    ready = false;
    queue_.first.close();
    if (loginPending_) {
        wire::WindowsLoginResult result;
        result.set_request_id(loginRequest_);
        (void)loginPending_->complete(std::move(result));
    }
    fileListPending_.closeAll([](std::uint64_t id) {
        wire::FileListResult result;
        result.set_request_id(id);
        result.set_success(false);
        result.set_error(wire::FILE_ERROR_CANCELLED);
        return result;
    });
    fileStatPending_.closeAll([](std::uint64_t id) {
        wire::FileStatResult result;
        result.set_request_id(id);
        result.set_success(false);
        result.set_error(wire::FILE_ERROR_CANCELLED);
        return result;
    });
    execPending_.closeAll([](std::uint64_t id) {
        wire::ExecCommandResult result;
        result.set_request_id(id);
        result.set_success(false);
        result.set_error(wire::EXEC_ERROR_CANCELLED);
        result.set_exit_code(-1);
        return result;
    });
    desktopActionPending_.closeAll([](std::uint64_t id) {
        wire::DesktopActionResult result;
        result.set_request_id(id);
        result.set_success(false);
        result.set_error(wire::DESKTOP_TOOL_ERROR_FAILED);
        return result;
    });
}
} // namespace ultraterimal::server
