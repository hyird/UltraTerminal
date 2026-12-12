#include "features/desktop/tool.runtime.h"

#include <chrono>
#include <exception>
#include <memory>
#include <stdexcept>
#include <utility>

#include <ruvia/asio_bridge.h>
#include <ruvia/blocking_pool.h>

#include "features/connection/connection.transport.h"
#include "features/connection/deadline.runtime.h"
#include "platform/platform.transport.h"
#include "platform/windows/desktop_launch.transport.h"
#include "platform/windows/handle.types.h"
#include "platform/windows/pipe.transport.h"

namespace ultraterimal::agent {
namespace {
struct DesktopToolTimeoutError : std::runtime_error {
    DesktopToolTimeoutError() : std::runtime_error("Desktop tool timed out") {}
};

struct ToolResources {
    std::uint32_t sessionId = 0;
    std::unique_ptr<NamedPipeTransport> pipe;
    std::unique_ptr<DesktopProcess> child;
};

asio::awaitable<wire::DesktopToolMessage> invokeDesktopTool(ruvia::event_loop loop, const std::filesystem::path& desktopExecutable, wire::DesktopToolMessage request) {
    if (desktopExecutable.empty()) {
        throw std::runtime_error("Desktop tool executable unavailable");
    }
    auto launch = ruvia::run_blocking_joined(loop.worker(), [executor = ruvia::asio_executor(loop), executable = desktopExecutable] {
        const auto selected = currentDesktopSession();
        if (!selected || selected == 0xffffffff) {
            throw std::runtime_error("No active desktop session");
        }
        DesktopIdentity identity(selected);
        ToolResources out;
        out.sessionId = identity.session();
        out.pipe = std::make_unique<NamedPipeTransport>(executor, identity.pipeSid());
        out.child = std::make_unique<DesktopProcess>(executor, identity, executable, out.pipe->name(), DesktopWorkerRole::kTool);
        return out;
    });
    auto resources = (co_await ruvia::as_awaitable(std::move(launch))).take_value();
    bool timedOut = false;
    ScopedDeadline deadline;
    deadline.arm(std::chrono::seconds(15), [&resources, &timedOut] {
        timedOut = true;
        resources.pipe->cancel();
        try {
            resources.child->terminate();
        } catch (...) {
        }
    });

    wire::DesktopToolMessage reply;
    std::exception_ptr failure;
    try {
        co_await resources.pipe->accept(resources.child->id(), resources.sessionId);
        co_await resources.pipe->send(request.SerializeAsString());
        const auto rawReply = co_await resources.pipe->receive();
        auto decoded = protocol::decodeDesktopToolMessage(rawReply);
        if (!decoded) {
            throw std::runtime_error("Invalid desktop tool reply");
        }
        reply = std::move(*decoded);
    } catch (...) {
        failure = std::current_exception();
    }

    deadline.disarm();
    resources.pipe->cancel();
    resources.pipe.reset();
    deadline.arm(std::chrono::seconds(2), [&resources] {
        try {
            resources.child->terminate();
        } catch (...) {
        }
    });
    try {
        (void)co_await resources.child->wait();
    } catch (...) {
    }
    deadline.disarm();
    resources.child.reset();
    if (timedOut) {
        throw DesktopToolTimeoutError{};
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
    co_return reply;
}
} // namespace

asio::awaitable<void> runDesktopSnapshot(ruvia::event_loop loop, ConnectionConfig config, std::filesystem::path desktopExecutable, wire::DesktopSnapshotStart request, std::optional<wire::DesktopToolErrorCode> immediateError) {
    if (!loop.worker().is_current()) {
        throw std::logic_error("Desktop tool must run on its bound event loop");
    }
    wire::DesktopSnapshotResult result;
    result.set_snapshot_id(request.snapshot_id());
    if (immediateError) {
        result.set_success(false);
        result.set_error(*immediateError);
    } else {
        try {
            wire::DesktopToolMessage toolRequest;
            *toolRequest.mutable_snapshot_request() = request;
            auto reply = co_await invokeDesktopTool(loop, desktopExecutable, std::move(toolRequest));
            if (reply.has_snapshot_result()) {
                result = std::move(*reply.mutable_snapshot_result());
            } else {
                result.set_success(false);
                result.set_error(wire::DESKTOP_TOOL_ERROR_FAILED);
            }
        } catch (const DesktopToolTimeoutError&) {
            result.set_success(false);
            result.set_error(wire::DESKTOP_TOOL_ERROR_TIMEOUT);
        } catch (...) {
            result.set_success(false);
            result.set_error(wire::DESKTOP_TOOL_ERROR_UNAVAILABLE);
        }
    }

    auto transport = std::make_shared<DeviceTransport>(loop, config, protocol::kMaximumSnapshotBytes + 4096, wire::NativeConnect::DESKTOP_SNAPSHOT);
    ScopedDeadline deadline;
    deadline.arm(std::chrono::seconds(20), [transport] {
        transport->cancel();
    });
    try {
        auto credential = ruvia::run_blocking(loop.worker(), [file = config.credentialFile] {
            return loadCredential(file);
        });
        co_await transport->connect((co_await ruvia::as_awaitable(std::move(credential))).take_value());
        co_await transport->send(result.SerializeAsString());
        deadline.disarm();
        co_await transport->close();
    } catch (...) {
        deadline.disarm();
        transport->cancel();
    }
}

asio::awaitable<wire::DesktopActionResult> runDesktopAction(ruvia::event_loop loop, std::filesystem::path desktopExecutable, wire::DesktopActionRequest request) {
    if (!loop.worker().is_current()) {
        throw std::logic_error("Desktop tool must run on its bound event loop");
    }
    wire::DesktopActionResult result;
    result.set_request_id(request.request_id() ? request.request_id() : 1);
    try {
        wire::DesktopToolMessage toolRequest;
        *toolRequest.mutable_action_request() = request;
        auto reply = co_await invokeDesktopTool(loop, desktopExecutable, std::move(toolRequest));
        if (reply.has_action_result()) {
            co_return std::move(*reply.mutable_action_result());
        }
        result.set_success(false);
        result.set_error(wire::DESKTOP_TOOL_ERROR_FAILED);
        co_return result;
    } catch (const DesktopToolTimeoutError&) {
        result.set_success(false);
        result.set_error(wire::DESKTOP_TOOL_ERROR_TIMEOUT);
        co_return result;
    } catch (...) {
        result.set_success(false);
        result.set_error(wire::DESKTOP_TOOL_ERROR_UNAVAILABLE);
        co_return result;
    }
}
} // namespace ultraterimal::agent
