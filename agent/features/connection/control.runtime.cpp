#include "control.runtime.h"

#include <algorithm>
#include <asio/experimental/awaitable_operators.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <chrono>
#include <exception>
#include <optional>
#include <random>
#include <stdexcept>
#include <utility>

#include <ruvia/asio_bridge.h>
#include <ruvia/blocking_pool.h>
#include <ruvia/worker_pool.h>
#include <ruvia/worker_timer.h>

#include "config/version.config.h"
#include "connection.transport.h"
#include "control_actions.runtime.h"
#include "control_queue.runtime.h"
#include "control_sessions.runtime.h"
#include "control_tasks.runtime.h"
#include "deadline.runtime.h"
#include "features/logging/log.runtime.h"
#include "features/update/delivery.runtime.h"
#include "platform/platform.transport.h"
#ifdef _WIN32
#include "platform/windows/desktop_launch.transport.h"
#endif
#include "ultraterimal/protocol/message.protocol.h"

namespace ultraterimal::agent {
namespace {
wire::Envelope makeHello(const ConnectionConfig& config, Capabilities capabilities, bool desktop = false) {
    wire::Envelope hello;
    hello.set_protocol_version(protocol::kVersion);
    hello.set_sequence(1);
    hello.mutable_hello()->set_device_id(config.deviceId);
    hello.mutable_hello()->set_agent_version(kAgentVersion);
    auto* reported = hello.mutable_hello()->mutable_capabilities();
    reported->set_platform(std::string(platformName()));
    reported->set_file_transfer(true);
    reported->set_exec_command(true);
    const bool systemPower = canManageSystemPower();
    reported->set_agent_update(desktop && systemPower);
    reported->set_system_restart(systemPower);
    reported->set_boot_time_unix_seconds(systemBootTimeUnixSeconds());
#ifdef _WIN32
    reported->set_terminal(capabilities.conpty || capabilities.winpty);
    reported->set_windows_login_settings(true);
    const auto selected = currentDesktopSession();
    const bool desktopAvailable = desktop && selected && selected != 0xffffffff &&
                                  (!capabilities.processSession || capabilities.attachedDisplays);
    reported->set_capture_available(desktopAvailable);
    reported->set_desktop_automation(desktopAvailable);
    reported->set_desktop_audio(desktopAvailable);
#else
    (void)capabilities;
    reported->set_terminal(true);
    reported->set_windows_login_settings(false);
    reported->set_capture_available(false);
    reported->set_desktop_automation(false);
#endif
    return hello;
}
} // namespace

asio::awaitable<ControlCheck> checkControlConnection(ruvia::event_loop_ref loop, ConnectionConfig config) {
    auto transport = std::make_shared<DeviceTransport>(loop, config, protocol::kMaximumControlBytes);
    ScopedDeadline deadline;
    deadline.arm(config.connectTimeout * 2, [transport] { transport->cancel(); });
    try {
        auto startup = ((co_await ruvia::as_awaitable(ruvia::run_blocking(loop.worker(), [file = config.credentialFile] {
                            return std::pair(loadCredential(file), detectCapabilities());
                        }))).take_value());
        co_await transport->connect(std::move(startup.first));
        co_await transport->send(encodeControl(makeHello(config, startup.second)));
        auto responseBytes = co_await transport->receive();
        if (responseBytes.size() > protocol::kMaximumControlBytes) {
            throw std::runtime_error("Control response exceeds limit");
        }
        auto response = protocol::decodeMessage(responseBytes);
        if (!response || !response->has_welcome()) {
            throw std::runtime_error("Gateway did not accept the control handshake");
        }
        const auto heartbeatSeconds = response->welcome().heartbeat_seconds();
        const auto sequence = response->sequence();
        wire::Envelope heartbeat;
        heartbeat.set_protocol_version(protocol::kVersion);
        heartbeat.set_sequence(2);
        heartbeat.mutable_heartbeat()->set_monotonic_milliseconds(static_cast<unsigned long long>(
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()));
        auto heartbeatBytes = protocol::encodeMessage(heartbeat);
        if (!heartbeatBytes) {
            throw std::runtime_error("Cannot encode heartbeat");
        }
        co_await transport->send(std::move(*heartbeatBytes));
        responseBytes = co_await transport->receive();
        if (responseBytes.size() > protocol::kMaximumControlBytes) {
            throw std::runtime_error("Control response exceeds limit");
        }
        response = protocol::decodeMessage(responseBytes);
        if (!response || !response->has_heartbeat() || response->sequence() <= sequence) {
            throw std::runtime_error("Invalid or replayed heartbeat acknowledgment");
        }
        deadline.disarm();
        co_await transport->close();
        co_return ControlCheck{heartbeatSeconds};
    } catch (...) {
        deadline.disarm();
        transport->cancel();
        throw;
    }
}
struct ControlRuntime::State : std::enable_shared_from_this<State> {
    ruvia::event_loop_ref loop;
    ruvia::worker_pool* loopPool = nullptr;
    ruvia::stop_source stopSource;
    ConnectionConfig config;
    ScopedDeadline deadline;
    asio::steady_timer backoff{ruvia::asio_executor(loop)};
    std::filesystem::path executable;
    ConsoleSessionEvents* consoleEvents;
    std::string credential;
    std::unique_ptr<DeviceTransport> transport;
    std::uint64_t incomingSequence = 0;
    ControlStatistics statistics;
    std::mt19937 random{std::random_device{}()};
    AgentLogBuffer logs{std::to_string(random()) + "-" + std::to_string(random())};
    bool logsSupported = false, logPending = false, connectionFailureLogged = false;
    bool started = false, stopping = false, ended = false, heartbeatPending = false;
    unsigned heartbeatSeconds = 0;

    struct Connection {
        ControlSendQueue replies;
        ControlTasks tasks;
        ControlActions actions;
        ControlSessions sessions;
        UpdateDelivery updates;

        explicit Connection(State& state)
            : replies(state.loop.worker()), tasks(state.loop, state.loopPool, [&state] { state.disconnect(); }),
              actions{tasks, replies, state.config, state.executable}, sessions(tasks, replies, state.statistics, state.logs),
              updates(state.loop, state.executable, state.config, replies, state.logs) {}
        void cancel() {
            replies.close();
            tasks.cancel();
            sessions.cancel();
            updates.cancel();
        }
    };
    std::optional<Connection> connection;

    State(ruvia::event_loop_ref owner, ConnectionConfig settings, std::filesystem::path path, ConsoleSessionEvents* events, ruvia::worker_pool* pool)
        : loop(owner), loopPool(pool), config(std::move(settings)), executable(std::move(path)), consoleEvents(events) {
        if (!executable.empty() && !executable.is_absolute()) {
            throw std::invalid_argument("Agent executable must be absolute");
        }
    }

    void connectionFailure(wire::AgentLog::Event event) {
        if (!stopping && !connectionFailureLogged) {
            logs.record(event);
            connectionFailureLogged = true;
        }
    }

    void disconnect() {
        if (ended) {
            return;
        }
        ended = true;
        statistics.connected = false;
        deadline.disarm();
        if (connection) {
            connection->cancel();
        }
        if (transport) {
            transport->cancel();
        }
    }
    void stop() {
        stopping = true;
        stopSource.request_stop();
        disconnect();
        backoff.cancel();
    }
    void armDeadline(std::chrono::seconds duration) {
        deadline.arm(duration, [weak = weak_from_this()] {
            if (const auto self = weak.lock()) {
                self->connectionFailure(self->statistics.connected ? wire::AgentLog::HEARTBEAT_TIMEOUT : wire::AgentLog::CONNECT_FAILED);
                self->disconnect();
            }
        });
    }
    asio::awaitable<void> writeLoop() {
        try {
            while (auto bytes = co_await ruvia::as_awaitable(connection->replies.next())) {
                co_await transport->send(std::move(*bytes));
            }
        } catch (...) {
            connectionFailure(wire::AgentLog::WRITE_FAILED);
            disconnect();
            throw;
        }
    }
    ruvia::task<void> updateLoop() {
        try {
            co_await connection->updates.run();
        } catch (...) {
            disconnect();
            throw;
        }
    }
    ruvia::task<void> logLoop() {
        try {
            while (!ended && logsSupported) {
                // Never fill the control queue with diagnostics. One acknowledged batch at a time.
                if (!logPending && connection->replies.empty()) {
                    if (const auto* batch = logs.next()) {
                        wire::Envelope message;
                        *message.mutable_agent_logs() = *batch;
                        connection->replies.enqueue(std::move(message));
                        logPending = true;
                    }
                }
                if (co_await ruvia::sleep_for(loop.worker(), std::chrono::seconds(1), connection->tasks.token()) != ruvia::sleep_status::elapsed) {
                    co_return;
                }
            }
        } catch (...) {
            disconnect();
            throw;
        }
    }
    ruvia::task<void> heartbeatLoop() {
        try {
            while (!ended) {
                if (!heartbeatPending) {
                    wire::Envelope message;
                    message.mutable_heartbeat()->set_monotonic_milliseconds(static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()));
                    connection->replies.enqueue(std::move(message));
                    heartbeatPending = true;
                    armDeadline(std::chrono::seconds(heartbeatSeconds * 3));
                }
                if (co_await ruvia::sleep_for(loop.worker(), std::chrono::seconds(heartbeatSeconds), connection->tasks.token()) != ruvia::sleep_status::elapsed) {
                    co_return;
                }
            }
        } catch (...) {
            disconnect();
            throw;
        }
    }
    void route(wire::Envelope& message) {
        switch (message.body_case()) {
        case wire::Envelope::kHeartbeat:
            if (!heartbeatPending || !message.session_id().empty() || !message.channel_id().empty()) {
                throw std::runtime_error("Unexpected heartbeat acknowledgment");
            }
            heartbeatPending = false;
            deadline.disarm();
            ++statistics.acknowledgments;
            break;
        case wire::Envelope::kAgentLogAck:
            if (!logsSupported || !logPending || !logs.acknowledge(message.agent_log_ack().sequence())) {
                throw std::runtime_error("Unexpected log acknowledgment");
            }
            logPending = false;
            break;
        case wire::Envelope::kAgentUpdate:
        case wire::Envelope::kAgentUpdateAck:
            connection->updates.receive(std::move(message));
            break;
        case wire::Envelope::kSessionOpen:
            connection->sessions.open(message, config, credential, executable, consoleEvents);
            break;
        case wire::Envelope::kSessionClose:
            connection->sessions.close(message.session_id());
            break;
        default:
            if (!connection->actions.handle(message)) {
                throw std::runtime_error("Unexpected control message type");
            }
        }
    }
    asio::awaitable<void> readLoop() {
        try {
            while (!ended) {
                const auto bytes = co_await transport->receive();
                if (ended) {
                    co_return;
                }
                auto message = protocol::decodeMessage(bytes);
                if (!message || message->sequence() <= incomingSequence) {
                    throw std::runtime_error("Invalid or replayed control message");
                }
                incomingSequence = message->sequence();
                if (heartbeatPending && heartbeatSeconds > 0) {
                    armDeadline(std::chrono::seconds(heartbeatSeconds * 3));
                }
                route(*message);
            }
        } catch (...) {
            connectionFailure(wire::AgentLog::READ_FAILED);
            disconnect();
            throw;
        }
    }
    asio::awaitable<void> connect() {
        transport = std::make_unique<DeviceTransport>(loop, config, protocol::kMaximumControlBytes);
        auto startup = ((co_await ruvia::as_awaitable(ruvia::run_blocking(loop.worker(), [file = config.credentialFile] {
                            return std::pair(loadCredential(file), detectCapabilities());
                        }))).take_value());
        credential = std::move(startup.first);
        co_await transport->connect(credential);
        armDeadline(config.connectTimeout);
        co_await transport->send(encodeControl(makeHello(config, startup.second, !executable.empty())));
        const auto bytes = co_await transport->receive();
        const auto welcome = protocol::decodeMessage(bytes);
        if (!welcome || !welcome->has_welcome() || !welcome->session_id().empty() || !welcome->channel_id().empty()) {
            throw std::runtime_error("Gateway did not accept the control handshake");
        }
        deadline.disarm();
        if (stopping || ended) {
            throw std::runtime_error("Control connection was cancelled");
        }
        incomingSequence = welcome->sequence();
        heartbeatSeconds = welcome->welcome().heartbeat_seconds();
        logsSupported = welcome->welcome().agent_logs();
        statistics.connected = true;
        ++statistics.connections;
        logs.record(wire::AgentLog::CONNECTED);
    }
    static asio::awaitable<void> runConnections(std::shared_ptr<State> self) {
        if (self->started) {
            throw std::logic_error("Control runtime can only run once");
        }
        self->started = true;
        self->logs.record(wire::AgentLog::STARTED);
        // Missing or unreadable local identity is a startup error, not a retry loop.
        (void)((co_await ruvia::as_awaitable(ruvia::run_blocking(self->loop.worker(), [file = self->config.credentialFile] {
                   return loadCredential(file);
               }))).take_value());
        auto retry = std::chrono::milliseconds(500);
        while (!self->stopping) {
            self->ended = false;
            self->incomingSequence = 0;
            self->heartbeatPending = false;
            self->logPending = false;
            self->connectionFailureLogged = false;
            const auto startedAt = std::chrono::steady_clock::now();
            std::exception_ptr fatal;
            bool established = false;
            ++self->statistics.attempts;
            try {
                co_await self->connect();
                established = true;
                using namespace asio::experimental::awaitable_operators;
                self->connection.emplace(*self);
                co_await (self->writeLoop() && self->readLoop() && ruvia::as_awaitable(self->heartbeatLoop()) &&
                          ruvia::as_awaitable(self->updateLoop()) && ruvia::as_awaitable(self->logLoop()));
            } catch (const std::bad_alloc&) {
                fatal = std::current_exception();
                self->disconnect();
                self->stopping = true;
            } catch (const std::exception&) {
                // No peer-controlled exception strings or credentials enter ordinary logs.
                self->connectionFailure(wire::AgentLog::CONNECT_FAILED);
                self->disconnect();
            }
            self->disconnect();
            if (self->connection) {
                co_await ruvia::as_awaitable(self->connection->tasks.join());
                self->connection.reset();
            }
            self->transport.reset();
            self->credential.clear();
            if (fatal) {
                std::rethrow_exception(fatal);
            }
            if (self->stopping) {
                break;
            }
            const auto uptime = std::chrono::steady_clock::now() - startedAt;
            if (uptime >= std::chrono::seconds(30) || (established && uptime >= std::chrono::seconds(5))) {
                retry = std::chrono::milliseconds(500);
            }
            std::uniform_int_distribution<long long> jitter(retry.count() / 2, retry.count());
            self->backoff.expires_after(std::chrono::milliseconds(jitter(self->random)));
            std::error_code error;
            co_await self->backoff.async_wait(asio::redirect_error(asio::use_awaitable, error));
            if (error && !self->stopping) {
                throw std::system_error(error);
            }
            retry = std::min(retry * 2, std::chrono::milliseconds(30000));
        }
    }
    ruvia::task<void> watchStop() {
        (void)co_await ruvia::sleep_until(loop.worker(), std::chrono::steady_clock::time_point::max(), stopSource.token());
        stop();
    }
    static asio::awaitable<void> runAndStop(std::shared_ptr<State> self) {
        try {
            co_await runConnections(self);
        } catch (...) {
            self->stopSource.request_stop();
            throw;
        }
        self->stopSource.request_stop();
    }
    static asio::awaitable<void> runOwned(std::shared_ptr<State> self) {
        using namespace asio::experimental::awaitable_operators;
        co_await (runAndStop(self) && ruvia::as_awaitable(self->watchStop()));
    }
};
ControlRuntime::ControlRuntime(ruvia::event_loop_ref loop, ConnectionConfig config, std::filesystem::path desktopExecutable, ConsoleSessionEvents* consoleEvents, ruvia::worker_pool* loopPool)
    : state_(std::make_shared<State>(std::move(loop), std::move(config), std::move(desktopExecutable), consoleEvents, loopPool)) {}
ControlRuntime::~ControlRuntime() { stop(); }
asio::awaitable<void> ControlRuntime::run() { return State::runOwned(state_); }
void ControlRuntime::stop() {
    state_->stopSource.request_stop();
}
ControlStatistics ControlRuntime::statistics() const { return state_->statistics; }
} // namespace ultraterimal::agent
