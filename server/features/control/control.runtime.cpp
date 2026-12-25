#include "control.runtime.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <utility>

namespace ultraterimal::server {
ControlConnection::ControlConnection(ruvia::worker_ref worker) : worker_(std::move(worker)), queue_(worker_, 32) {}
ruvia::task<std::optional<wire::WindowsLoginResult>> ControlConnection::windowsLogin(wire::WindowsLoginRequest request) {
    if (!ready || !capabilities.windows_login_settings()) {
        co_return std::nullopt;
    }
    co_return co_await loginPending_.send(*this, 1, std::chrono::seconds(5), [&](std::uint64_t id) {
        request.set_request_id(id);
        wire::Envelope envelope;
        envelope.mutable_windows_login_request()->Swap(&request);
        return envelope;
    });
}
bool ControlConnection::windowsLoginReply(const wire::WindowsLoginResult& result) {
    return loginPending_.reply(result.request_id(), result);
}
bool ControlConnection::enqueueRestart(wire::WindowsRestartRequest request) {
    if (!ready || !capabilities.system_restart() || request.operation_id().empty() ||
        std::find(sentRestartOperations_.begin(), sentRestartOperations_.end(), request.operation_id()) != sentRestartOperations_.end()) {
        return false;
    }
    // Keep a bounded FIFO correlation history so long-lived connections never lock
    // out future restarts after 128 operations while rolling back on definite reject.
    std::optional<std::string> evicted;
    if (sentRestartOperations_.size() >= 128) {
        evicted = std::move(sentRestartOperations_.front());
        sentRestartOperations_.pop_front();
    }
    sentRestartOperations_.push_back(request.operation_id());
    const auto rollbackHistory = [&] {
        sentRestartOperations_.pop_back();
        if (evicted) {
            sentRestartOperations_.push_front(std::move(*evicted));
        }
    };
    try {
        wire::Envelope envelope;
        envelope.mutable_windows_restart_request()->Swap(&request);
        if (!enqueue(std::move(envelope))) {
            rollbackHistory();
            return false;
        }
    } catch (...) {
        rollbackHistory();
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
    if (!bytes || bytes->size() > protocol::kMaximumControlBytes || queuedBytes_ + bytes->size() > kQueueBytes) {
        return false;
    }
    const auto size = bytes->size();
    if (!queue_.push(std::move(*bytes))) {
        return false;
    }
    queuedBytes_ += size;
    ++sequence_;
    return true;
}
ruvia::task<std::optional<std::string>> ControlConnection::receive(ruvia::stop_token stop) {
    auto result = co_await queue_.receive({.stop_token_ = std::move(stop)});
    if (!result.has_value()) {
        co_return std::nullopt;
    }
    auto bytes = std::move(result).take_value();
    queuedBytes_ -= bytes.size();
    co_return bytes;
}
void ControlConnection::setAbortTransport(std::function<void()> abort) noexcept {
    abortTransport_ = std::move(abort);
}
ruvia::task<bool> ControlConnection::supersedeAndWait(std::chrono::milliseconds timeout) {
    if (retired_) {
        co_return true;
    }
    if (retiredWaiter_) {
        co_return false;
    }
    superseded_ = true;
    close();
    Mailbox<bool> waiter(worker_);
    retiredWaiter_.emplace(waiter.reply());
    const auto result = co_await waiter.receive({.timeout_ = timeout}, MailboxTimeout::kCloseIfEmpty);
    retiredWaiter_.reset();
    co_return result.has_value() && result.value();
}
void ControlConnection::notifyRetired() noexcept {
    retired_ = true;
    if (retiredWaiter_) {
        (void)retiredWaiter_->complete(true);
        retiredWaiter_.reset();
    }
}
void ControlConnection::close() {
    ready = false;
    queue_.discard();
    queuedBytes_ = 0;
    if (auto abort = std::exchange(abortTransport_, {})) {
        abort();
    }
    loginPending_.closeAll([](std::uint64_t id) {
        wire::WindowsLoginResult result;
        result.set_request_id(id);
        return result;
    });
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
