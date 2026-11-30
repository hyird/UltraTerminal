#include <algorithm>
#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/signal_set.hpp>
#include <blocking_pool.h>
#include <csignal>
#include <event_loop.h>
#include <exception>
#include <filesystem>
#include <future>
#include <iostream>
#include <optional>
#include <stop_token>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include "config/command_line.config.h"
#include "config/version.config.h"
#include "features/connection/control.runtime.h"
#include "features/enrollment/enrollment.runtime.h"
#include "features/update/update.runtime.h"
#include "platform/platform.transport.h"
#ifdef _WIN32
#include "features/desktop/worker.runtime.h"
#include "platform/windows/desktop_process.transport.h"
#include "platform/windows/desktop_tool.transport.h"
#include "platform/windows/idd_install.transport.h"
#include "platform/windows/login_install.transport.h"
#include "platform/windows/pipe.transport.h"
#endif

namespace {
void runControlLoop(const ultraterimal::agent::ConnectionConfig& config, ultraterimal::agent::ConsoleSessionEvents* consoleEvents, std::stop_token serviceStop, bool watchSignals) {
    using namespace ultraterimal::agent;
    const auto coreCount = std::max<std::size_t>(1u, std::thread::hardware_concurrency());
    const auto serviceThreads = std::min<std::size_t>(coreCount, 2u);
    const auto blockingThreads = std::clamp<std::size_t>(coreCount * 2u, 4u, 8u);
    ruvia::blocking_pool blockingPool{{.thread_count_ = blockingThreads, .queue_capacity_ = 64}};
    ruvia::event_loop_pool loopPool{{.loop_count_ = serviceThreads, .queue_capacity_ = 256, .blocking_pool_ = &blockingPool}};
    auto controlLoop = loopPool.loop_for("control");
    ControlRuntime runtime(controlLoop, config, agentExecutablePath(), consoleEvents, &loopPool);
    std::optional<asio::signal_set> signals;
    if (watchSignals) {
        signals.emplace(controlLoop.io_context(), SIGINT, SIGTERM);
        signals->async_wait([&](std::error_code error, int) {
            if (!error) {
                runtime.stop();
            }
        });
    }
    std::stop_callback cancellation(serviceStop, [&] { runtime.stop(); });
    std::promise<std::exception_ptr> completed;
    auto doneFuture = completed.get_future();
    loopPool.start();
    asio::co_spawn(controlLoop.executor(), runtime.run(), [&](std::exception_ptr error) {
        if (signals) {
            signals->cancel();
        }
        completed.set_value(std::move(error));
        loopPool.request_stop();
    });
    const auto failure = doneFuture.get();
    loopPool.join();
    blockingPool.join();
    if (failure) {
        std::rethrow_exception(failure);
    }
}
} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    (void)SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
#else
int main(int argc, char** argv) {
#endif
    using namespace ultraterimal::agent;
    bool background = false;
    try {
#ifdef _WIN32
        std::vector<std::wstring_view> arguments;
        for (int i = 1; i < argc; ++i) {
            arguments.emplace_back(argv[i]);
        }
        const auto options = parseCommandLine(arguments);
        background = options && (options->command == Command::kService || options->command == Command::kDesktop || options->command == Command::kDesktopTool || options->command == Command::kApplyUpdate);
        if (!options) {
            std::wcerr << options.error() << L'\n';
            return 2;
        }
#else
        std::vector<std::string_view> arguments;
        for (int i = 1; i < argc; ++i) {
            arguments.emplace_back(argv[i]);
        }
        const auto options = parseCommandLine(arguments);
        background = options && (options->command == Command::kService || options->command == Command::kApplyUpdate);
        if (!options) {
            std::cerr << options.error() << '\n';
            return 2;
        }
#endif
        switch (options->command) {
        case Command::kApplyUpdate:
            return runAgentUpdate();
        case Command::kHelp:
            std::cout << "Ultraterimal Agent\n"
                         "  --terminal-check  Verify local PTY/ConPTY without remote access\n"
                         "  --connection-check <config.json>  Verify authenticated native UDP/TCP control handshake\n"
                         "  --connect <config.json>  Maintain the control connection until Ctrl+C\n"
                         "  --enroll <bootstrap.json>  Read code/name JSON from stdin; emit connection config\n"
                         "  --probe      Report local API/display capabilities as JSON\n"
                         "  --status     Query service state\n"
                         "  --install    Register auto-start service (administrator/root)\n"
                         "  --start      Start installed service (administrator/root)\n"
                         "  --stop       Stop installed service (administrator/root)\n"
                         "  --uninstall  Remove stopped service (administrator/root)\n"
#ifdef _WIN32
                         "  --install-login-provider  Register bundled Windows login provider (administrator)\n"
                         "  --remove-login-provider   Unregister bundled Windows login provider (administrator)\n"
                         "  --install-idd             Install or update bundled virtual display driver (administrator)\n"
                         "  --remove-idd              Remove virtual display driver device (administrator)\n"
                         "  --desktop --session <id> --pipe <name> --parent <pid>  Internal desktop worker\n"
#endif
                         "  --service    Service entry point; not an interactive command\n"
                         "  --version    Print version\n"
                         "Sessions are authorized and managed by the platform.\n";
            break;
        case Command::kInstallLoginProvider:
#ifdef _WIN32
            installWindowsLoginProvider(agentExecutablePath().parent_path() / L"ultraterimal_login.dll");
#else
            throw std::runtime_error("Windows login provider is only supported on Windows");
#endif
            break;
        case Command::kRemoveLoginProvider:
#ifdef _WIN32
            removeWindowsLoginProvider(agentExecutablePath().parent_path() / L"ultraterimal_login.dll");
#else
            throw std::runtime_error("Windows login provider is only supported on Windows");
#endif
            break;
        case Command::kInstallIdd:
#ifdef _WIN32
        {
            const auto root = agentExecutablePath().parent_path();
            installIddDriver(root / L"idd", /*forceUpdate=*/false);
            std::error_code ec;
            std::filesystem::remove(root / L"idd_install.error", ec);
            std::cout << "idd_installed\n";
        }
#else
            throw std::runtime_error("IDD virtual display driver is only supported on Windows");
#endif
        break;
        case Command::kRemoveIdd:
#ifdef _WIN32
            removeIddDriver();
            std::cout << "idd_removed\n";
#else
            throw std::runtime_error("IDD virtual display driver is only supported on Windows");
#endif
            break;
        case Command::kDesktop:
        case Command::kDesktopTool: {
#ifdef _WIN32
            DesktopParent parent(options->windowsSession, options->parentProcess);
            const auto coreCount = std::max<std::size_t>(1u, std::thread::hardware_concurrency());
            ruvia::blocking_pool blockingPool{{.thread_count_ = coreCount, .queue_capacity_ = std::max<std::size_t>(64u, coreCount * 16u)}};
            ruvia::event_loop_pool loopPool{{.loop_count_ = 1, .queue_capacity_ = 256, .blocking_pool_ = &blockingPool}};
            auto workerLoop = loopPool.next_loop();
            auto pipe = NamedPipeTransport::connect(workerLoop.io_context().get_executor(), options->pipeName, options->parentProcess);
            std::promise<std::pair<std::exception_ptr, std::uint32_t>> completed;
            auto resultFuture = completed.get_future();
            loopPool.start();
            auto workerTask = options->command == Command::kDesktopTool
                                  ? runDesktopToolWorker(workerLoop, *pipe)
                                  : runDesktopWorker(workerLoop, blockingPool, *pipe, options->windowsSession);
            asio::co_spawn(workerLoop.executor(), std::move(workerTask), [&](std::exception_ptr error, std::uint32_t result) {
                pipe->cancel();
                completed.set_value({std::move(error), result});
                loopPool.request_stop();
            });
            const auto [failure, exitCode] = resultFuture.get();
            loopPool.join();
            blockingPool.join();
            if (failure) {
                std::rethrow_exception(failure);
            }
            return static_cast<int>(exitCode);
#else
            throw std::runtime_error("Desktop worker mode is not supported on this platform");
#endif
        }
        case Command::kEnroll: {
            const auto config = loadEnrollmentConfig(options->configPath);
            std::string input(4097, '\0');
            std::cin.read(input.data(), static_cast<std::streamsize>(input.size()));
            input.resize(static_cast<std::size_t>(std::cin.gcount()));
            asio::io_context io;
            ruvia::blocking_pool blockingPool{{.thread_count_ = 1, .queue_capacity_ = 4}};
            ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = &blockingPool});
            ConnectionConfig result;
            std::exception_ptr failure;
            asio::co_spawn(attachment.loop().executor(), enrollDevice(attachment.loop(), config, std::move(input)), [&](std::exception_ptr error, ConnectionConfig value) {
                failure = error;
                result = std::move(value);
                attachment.request_stop();
            });
            attachment.run();
            if (failure) {
                std::rethrow_exception(failure);
            }
            std::cout << connectionConfigJson(result) << '\n';
            break;
        }
        case Command::kConnectionCheck: {
            const auto config = loadConnectionConfig(options->configPath);
            asio::io_context io;
            ruvia::blocking_pool blockingPool{{.thread_count_ = 1, .queue_capacity_ = 4}};
            ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = &blockingPool});
            ControlCheck result;
            std::exception_ptr failure;
            asio::co_spawn(attachment.loop().executor(), checkControlConnection(attachment.loop(), config), [&](std::exception_ptr error, ControlCheck value) {
                failure = error;
                result = value;
                attachment.request_stop();
            });
            attachment.run();
            if (failure) {
                std::rethrow_exception(failure);
            }
            std::cout << "Control handshake and heartbeat passed; interval=" << result.heartbeatSeconds << "s\n";
            break;
        }
        case Command::kConnect: {
            const auto config = loadConnectionConfig(options->configPath);
            runControlLoop(config, nullptr, {}, true);
            break;
        }
        case Command::kVersion:
            std::cout << kAgentVersion << '\n';
            break;
        case Command::kProbe:
            std::cout << capabilityJson(detectCapabilities()) << '\n';
            break;
        case Command::kTerminalCheck: {
            const auto result = checkLocalTerminal();
#ifdef _WIN32
            constexpr const char* kTerminalName = "ConPTY";
#else
            constexpr const char* kTerminalName = "PTY";
#endif
            if (result.exitCode || !result.markerReceived) {
                throw std::runtime_error(std::string(kTerminalName) + " diagnostic failed");
            }
            std::cout << kTerminalName << " diagnostic passed\n";
            break;
        }
        case Command::kStatus:
            std::cout << serviceStatus() << '\n';
            break;
        case Command::kService:
            dispatchService([](std::stop_token stop, ConsoleSessionEvents& consoleEvents) {
                const auto config = loadConnectionConfig(serviceConfigPath());
                runControlLoop(config, &consoleEvents, std::move(stop), false);
            });
            break;
        case Command::kInstall:
            installService();
            std::cout << "installed\n";
            break;
        case Command::kUninstall:
            uninstallService();
            std::cout << "uninstalled\n";
            break;
        case Command::kStart:
            startService();
            std::cout << "running\n";
            break;
        case Command::kStop:
            stopService();
            std::cout << "stopped\n";
            break;
        }
        return 0;
    } catch (const std::exception& error) {
        if (!background) {
            std::cerr << "Agent error: " << error.what() << '\n';
        }
        return 1;
    }
}
