#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <cfgmgr32.h>
#include <chrono>
#include <exception>
#include <filesystem>
#include <iostream>
#include <setupapi.h>
#include <stdexcept>
#include <string_view>
#include <utility>

#include <windows.h>

#include <ruvia/asio_bridge.h>
#include <ruvia/event_loop_ref.h>

#include "platform/windows/desktop_launch.transport.h"
#include "platform/windows/idd/idd_control.protocol.h"
#include "platform/windows/pipe.transport.h"
#include "ultraterimal/protocol/message.protocol.h"

namespace {
using namespace ultraterimal;
using namespace std::chrono_literals;

void require(bool condition, const char* reason) {
    if (!condition) {
        throw std::runtime_error(reason);
    }
}

DEVINST iddAdapter() {
    struct Devices {
        HDEVINFO handle;
        ~Devices() { SetupDiDestroyDeviceInfoList(handle); }
    } devices{SetupDiGetClassDevsW(&agent::idd::kControlInterface, nullptr, nullptr, DIGCF_DEVICEINTERFACE | DIGCF_PRESENT)};
    SP_DEVINFO_DATA info{};
    info.cbSize = sizeof(info);
    require(devices.handle != INVALID_HANDLE_VALUE && SetupDiEnumDeviceInfo(devices.handle, 0, &info), "IDD control interface missing");
    return info.DevInst;
}

bool monitorPresent(DEVINST adapter) {
    ULONG status = 0, problem = 0;
    require(CM_Get_DevNode_Status(&status, &problem, adapter, 0) == CR_SUCCESS && (status & DN_STARTED) && !problem, "IDD adapter stopped");
    DEVINST child = 0;
    auto result = CM_Get_Child(&child, adapter, 0);
    while (result == CR_SUCCESS) {
        wchar_t id[MAX_DEVICE_ID_LEN]{};
        require(CM_Get_Device_IDW(child, id, MAX_DEVICE_ID_LEN, 0) == CR_SUCCESS, "Cannot identify IDD child");
        if (std::wstring_view(id).starts_with(L"DISPLAY\\")) {
            return true;
        }
        result = CM_Get_Sibling(&child, child, 0);
    }
    require(result == CR_NO_SUCH_DEVNODE, "Cannot enumerate IDD monitors");
    return false;
}

asio::awaitable<void> expectMonitor(DEVINST adapter, bool present, const char* stage) {
    asio::steady_timer timer(co_await asio::this_coro::executor);
    const auto until = std::chrono::steady_clock::now() + 3s;
    while (monitorPresent(adapter) != present) {
        require(std::chrono::steady_clock::now() < until, stage);
        timer.expires_after(50ms);
        co_await timer.async_wait(asio::use_awaitable);
    }
    std::cout << stage << ": adapter started, monitor " << (present ? "present" : "absent") << std::endl;
}

class Session {
  public:
    Session(ruvia::event_loop_ref loop, const agent::DesktopIdentity& user, const std::filesystem::path& executable)
        : session_(user.session()), pipe_(ruvia::asio_executor(loop), user.pipeSid()), process_(ruvia::asio_executor(loop), user, executable, pipe_.name()) {}

    asio::awaitable<void> start(bool writable) {
        co_await pipe_.accept(process_.id(), session_);
        wire::Envelope request;
        request.mutable_desktop_start()->set_windows_session_id(session_);
        request.mutable_desktop_start()->set_write_control(writable);
        co_await send(std::move(request));
        co_await keyFrame(false);
    }

    asio::awaitable<void> resize() {
        wire::Envelope request;
        request.set_channel_id("input");
        auto* mode = request.mutable_desktop_resize();
        mode->set_request_id(1);
        mode->set_width(1422);
        mode->set_height(824);
        co_await send(std::move(request));
        co_await keyFrame(true);
    }

    asio::awaitable<void> close() {
        wire::Envelope request;
        request.mutable_session_close()->set_reason("completed");
        co_await send(std::move(request));
        require(co_await process_.wait() == 0, "Desktop did not exit cleanly");
    }

    asio::awaitable<void> kill() {
        process_.terminate();
        require(co_await process_.wait() == 1, "Desktop job was not terminated");
    }

  private:
    asio::awaitable<void> send(wire::Envelope message) {
        message.set_protocol_version(protocol::kVersion);
        message.set_session_id("idd-lifecycle");
        message.set_sequence(++sequence_);
        auto bytes = protocol::encodeMessage(message);
        require(bool(bytes), "Invalid desktop test command");
        co_await pipe_.send(std::move(*bytes));
    }

    asio::awaitable<void> keyFrame(bool resized) {
        bool accepted = !resized;
        std::uint32_t width = 0, height = 0;
        for (;;) {
            const auto bytes = co_await pipe_.receive();
            const auto packet = protocol::decodeMessage(bytes);
            require(packet && !packet->has_session_error(), "Desktop stream failed");
            if (packet->has_desktop_resize_result()) {
                require(packet->desktop_resize_result().applied(), "Custom mode rejected");
                accepted = true;
            } else if (packet->has_video_config() && accepted) {
                width = packet->video_config().width();
                height = packet->video_config().height();
            } else if (packet->has_video_frame() && width && packet->video_frame().key_frame()) {
                require(!packet->video_frame().data().empty(), "Empty desktop key frame");
                require(!resized || (width == 1422 && height == 824), "Custom display mode lost on capture rebuild");
                std::cout << "Desktop key frame: " << width << 'x' << height << std::endl;
                co_return;
            }
        }
    }

    std::uint32_t session_;
    std::uint64_t sequence_ = 0;
    agent::NamedPipeTransport pipe_;
    agent::DesktopProcess process_;
};

asio::awaitable<void> exercise(ruvia::event_loop_ref loop, std::filesystem::path executable) {
    const auto adapter = iddAdapter();
    agent::DesktopIdentity user(agent::currentDesktopSession());
    co_await expectMonitor(adapter, false, "Idle");
    Session first(loop, user, executable);
    co_await first.start(false);
    co_await expectMonitor(adapter, true, "First connection");
    Session second(loop, user, executable);
    co_await second.start(false);
    co_await first.close();
    co_await expectMonitor(adapter, true, "One remaining connection");
    co_await second.kill();
    co_await expectMonitor(adapter, false, "Last worker terminated");
    Session next(loop, user, executable);
    co_await next.start(true);
    co_await expectMonitor(adapter, true, "Reconnection");
    co_await next.resize();
    co_await expectMonitor(adapter, true, "Custom mode");
    co_await next.close();
    co_await expectMonitor(adapter, false, "Normal close");
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) {
        return 2;
    }
    // Only run on an isolated software-display or headless console with the
    // matching driver installed. Never switch a developer's visible desktop.
    if (!GetEnvironmentVariableW(L"ULTRATERIMAL_TEST_IDD", nullptr, 0)) {
        return 77;
    }
    try {
        asio::io_context io;
        ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = nullptr});
        std::exception_ptr failure;
        asio::co_spawn(ruvia::asio_executor(attachment.loop()), exercise(attachment.loop(), argv[1]), [&](std::exception_ptr error) {
            failure = error;
            attachment.request_stop();
        });
        attachment.run();
        if (failure) {
            std::rethrow_exception(failure);
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
