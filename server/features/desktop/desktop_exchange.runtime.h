#pragma once

#include <chrono>
#include <concepts>
#include <exception>
#include <optional>
#include <tuple>
#include <utility>

#include <ruvia/db_executor.h>
#include <ruvia/one_shot.h>
#include <ruvia/task.h>
#include <ruvia/worker_timer.h>

#include "common/task_scope.h"
#include "config/server.runtime.h"
#include "modules/identity/identity.service.h"

namespace ultraterimal::server {
namespace detail {
using Clock = std::chrono::steady_clock;
struct ChannelState {
    Clock::time_point deadline = Clock::now() + std::chrono::seconds(10);
    protocol::ChannelSource source = protocol::ChannelSource::kBrowser;
    std::optional<ChannelAuthorization> authorization;
    ruvia::web_worker_ref sessionWorker;
    std::shared_ptr<DesktopSession> session;
    std::shared_ptr<DesktopEndpoint> endpoint;
    bool owner = false;
    DesktopCloseOrigin origin() const {
        if (!authorization) {
            return DesktopCloseOrigin::kServer;
        }
        const bool video = authorization->purpose == wire::DESKTOP_VIDEO;
        if (source == protocol::ChannelSource::kAgent) {
            return video ? DesktopCloseOrigin::kAgentVideo : DesktopCloseOrigin::kAgentInput;
        }
        return video ? DesktopCloseOrigin::kBrowserVideo : DesktopCloseOrigin::kBrowserInput;
    }
};
inline void closeChannelSession(ChannelState& state, DesktopCloseReason reason) {
    if (!state.session) {
        return;
    }
    if (!state.sessionWorker.valid() || state.sessionWorker.is_current()) {
        state.session->close(reason, state.origin());
        return;
    }
    (void)state.sessionWorker.post([session = state.session, reason, origin = state.origin()](ruvia::web_worker_context&) -> ruvia::task<void> {
        session->close(reason, origin);
        co_return;
    });
}
inline void logSessionHealth(ChannelState& state) {
    if (!state.session) {
        return;
    }
    if (!state.sessionWorker.valid() || state.sessionWorker.is_current()) {
        state.session->logHealth();
        return;
    }
    (void)state.sessionWorker.post([session = state.session](ruvia::web_worker_context&) -> ruvia::task<void> {
        session->logHealth();
        co_return;
    });
}
inline ruvia::task<bool> forwardToSession(const ruvia::worker_ref& caller, ChannelState& state, wire::Envelope message, std::string rawBytes, std::size_t omittedPayloadBytes, ruvia::stop_token stop) {
    if (!state.sessionWorker.valid() || state.sessionWorker.is_current()) {
        co_return co_await state.session->forward(state.endpoint, std::move(message), std::move(stop), std::move(rawBytes), omittedPayloadBytes);
    }
    auto [completion, receiver] = ruvia::make_one_shot<WorkerRpcOutcome<bool>>(caller);
    const auto posted = state.sessionWorker.post([guard = WorkerRpcGuard<bool>(std::move(completion)), session = state.session, endpoint = state.endpoint, message = std::move(message), rawBytes = std::move(rawBytes), omittedPayloadBytes, stop](ruvia::web_worker_context&) mutable -> ruvia::task<void> {
        WorkerRpcOutcome<bool> out;
        try {
            out.value.emplace(co_await session->forward(std::move(endpoint), std::move(message), std::move(stop), std::move(rawBytes), omittedPayloadBytes));
        } catch (...) {
            out.failure = std::current_exception();
        }
        guard.answer(std::move(out));
    });
    if (!posted.accepted()) {
        co_return false;
    }
    auto waited = co_await receiver.wait({.stop_token_ = std::move(stop)});
    if (!waited.has_value()) {
        co_return false;
    }
    auto outcome = std::move(waited).take_value();
    if (outcome.failure) {
        std::rethrow_exception(outcome.failure);
    }
    co_return !outcome.aborted && outcome.value && *outcome.value;
}
template <typename Connection>
ruvia::task<void> writeChannel(Connection& socket, ChannelState& state, ruvia::task_scope& scope) {
    try {
        while (!scope.stop_requested()) {
            auto delivery = co_await state.endpoint->receive(scope.token());
            if (scope.stop_requested()) {
                break;
            }
            if (!delivery || state.session->closed()) {
                if (!state.session->closed()) {
                    closeChannelSession(state, DesktopCloseReason::kQueueClosed);
                }
                socket.abort();
                break;
            }
            if (delivery->ready()) {
                wire::Envelope ready;
                ready.set_protocol_version(protocol::kVersion);
                ready.set_sequence(1);
                ready.set_session_id(state.authorization->sessionId);
                ready.set_channel_id(state.authorization->channelId);
                ready.mutable_channel_ready()->set_purpose(state.authorization->purpose);
                ready.mutable_channel_ready()->set_desktop_optimization_contract(2);
                ready.mutable_channel_ready()->set_continuous_frames(true);
                if (state.authorization->purpose == wire::DESKTOP_INPUT) {
                    ready.mutable_channel_ready()->set_desktop_audio(true);
                }
                auto bytes = protocol::encodeMessageValidated(ready);
                if (!bytes) {
                    throw std::runtime_error("Invalid channel readiness");
                }
                co_await socket.binary(std::move(*bytes));
            } else {
                const auto writeStarted = Clock::now();
                const auto timing = DesktopSession::captureWriteTiming(*delivery, {});
                co_await socket.binary(delivery->takeBytes());
                if (timing.browserVideo) {
                    auto reported = timing;
                    reported.elapsed = Clock::now() - writeStarted;
                    if (!state.sessionWorker.valid() || state.sessionWorker.is_current()) {
                        state.session->writeCompleted(reported);
                    } else {
                        (void)state.sessionWorker.post([session = state.session, reported](ruvia::web_worker_context&) -> ruvia::task<void> {
                            session->writeCompleted(reported);
                            co_return;
                        });
                    }
                }
            }
        }
    } catch (const std::exception&) {
        closeChannelSession(state, DesktopCloseReason::kWriteFailed);
        socket.abort();
    }
}
template <typename Context, typename Connection>
ruvia::task<void> watchChannel(Context& context, Connection& socket, ChannelState& state, ruvia::task_scope& scope) {
    auto nextAuthorization = Clock::now();
    auto nextHealth = Clock::now() + std::chrono::seconds(30);
    try {
        while (co_await ruvia::sleep_for(context.worker(), std::chrono::seconds(1), scope.token()) == ruvia::sleep_status::elapsed) {
            if ((!state.session || !state.session->ready()) && Clock::now() >= state.deadline) {
                if (state.session) {
                    closeChannelSession(state, DesktopCloseReason::kSetupTimeout);
                }
                socket.abort();
                co_return;
            }
            if (state.session && state.session->closed()) {
                socket.abort();
                co_return;
            }
            if (!state.owner && state.session && state.session->ready()) {
                co_return;
            }
            if (state.owner && state.session && Clock::now() >= nextHealth) {
                logSessionHealth(state);
                nextHealth = Clock::now() + std::chrono::seconds(30);
            }
            if (state.owner && Clock::now() >= nextAuthorization) {
                auto& localRuntime = context.template worker_state<ServerRuntime>();
                const bool authorized = co_await localRuntime.sessions.authorized(ruvia::db(context), state.authorization->sessionId);
                if (!authorized) {
                    (void)co_await localRuntime.sessions.close(ruvia::db(context), state.authorization->userId, state.authorization->sessionId, SessionEnd::kPermissionRevoked);
                    closeChannelSession(state, DesktopCloseReason::kPermissionRevoked);
                    socket.abort();
                    co_return;
                }
                nextAuthorization = Clock::now() + std::chrono::seconds(5);
            }
        }
    } catch (const std::exception&) {
        if (state.session) {
            closeChannelSession(state, DesktopCloseReason::kAuthorizationCheckFailed);
        }
        socket.abort();
    }
}
template <typename Context, typename Connection, typename Identity>
ruvia::task<void> exchangeChannel(Context& context, Connection& socket, const Identity& identity, ChannelState& state, ruvia::task_scope& scope, std::optional<wire::ChannelPurpose> expectedPurpose) {
    auto first = co_await socket.read();
    if (!first || !first->is_binary() || first->text().size() > protocol::kMaximumControlBytes) {
        co_return;
    }
    auto open = protocol::decodeMessage(first->text());
    first.reset();
    if (!open || !open->has_channel_open() || open->sequence() != 1 || open->generation() || open->frame_id() || open->base_frame_id() ||
        !protocol::purposeMatches(wire::DESKTOP, open->channel_open().purpose()) || (expectedPurpose && open->channel_open().purpose() != *expectedPurpose)) {
        co_return;
    }
    auto& runtime = context.template worker_state<ServerRuntime>();
    if constexpr (std::same_as<Identity, UserIdentity>) {
        state.source = protocol::ChannelSource::kBrowser;
        state.authorization = co_await runtime.sessions.consumeBrowser(ruvia::db(context), identity, open->session_id(), open->channel_id(), open->channel_open().purpose(), open->channel_open().ticket());
    } else {
        state.source = protocol::ChannelSource::kAgent;
        state.authorization = co_await runtime.sessions.consumeAgent(ruvia::db(context), identity, open->session_id(), open->channel_id(), open->channel_open().purpose(), open->channel_open().ticket());
    }
    open->Clear(); // The live runtime does not retain bearer tickets.
    if (!state.authorization || scope.stop_requested()) {
        co_return;
    }
    state.sessionWorker = resolveWebWorker(state.authorization->sessionId);
    const auto attachLocal = [auth = *state.authorization, source = state.source, ioWorker = context.worker()](ServerRuntime& targetRuntime, const ruvia::worker_ref& ownerWorker) {
        auto found = targetRuntime.desktopSessions.find(auth.sessionId);
        std::shared_ptr<DesktopSession> session;
        bool owner = false;
        if (found == targetRuntime.desktopSessions.end()) {
            session = std::make_shared<DesktopSession>(ownerWorker, targetRuntime.shared->desktopBudget);
            targetRuntime.desktopSessions.emplace(auth.sessionId, session);
            owner = true;
        } else {
            session = found->second;
        }
        try {
            auto endpoint = session->attach(auth, source, ioWorker);
            return std::tuple{std::move(session), std::move(endpoint), owner};
        } catch (...) {
            if (owner) {
                targetRuntime.desktopSessions.erase(auth.sessionId);
            }
            throw;
        }
    };
    auto attached = co_await attachSessionOnWebWorker<DesktopSession, DesktopEndpoint>(
        context.worker(), runtime, state.sessionWorker, attachLocal,
        [sessionId = state.authorization->sessionId](ServerRuntime& targetRuntime, const std::shared_ptr<DesktopSession>& createdSession) {
            createdSession->close(DesktopCloseReason::kQueueClosed, DesktopCloseOrigin::kServer);
            targetRuntime.desktopSessions.erase(sessionId);
        });
    if (!attached) {
        co_return;
    }
    auto [session, endpoint, owner] = std::move(*attached);
    state.session = std::move(session);
    state.endpoint = std::move(endpoint);
    state.owner = owner;
    if (scope.stop_requested()) {
        co_return;
    }
    if (!state.endpoint) {
        closeChannelSession(state, DesktopCloseReason::kAttachRejected);
        co_return;
    }
    state.deadline = Clock::now() + std::chrono::seconds(60);
    scope.spawn(writeChannel(socket, state, scope));
    while (true) {
        auto incoming = co_await socket.read();
        if (!incoming) {
            closeChannelSession(state, DesktopCloseReason::kPeerClosed);
            break;
        }
        if (!incoming->is_binary()) {
            closeChannelSession(state, DesktopCloseReason::kPeerNonBinary);
            break;
        }
        auto decoded = protocol::decodeMessageForRelay(incoming->text());
        if (!decoded) {
            closeChannelSession(state, DesktopCloseReason::kMalformedMessage);
            break;
        }
        std::string rawBytes;
        if constexpr (requires { incoming->takeBytes(); }) {
            rawBytes = incoming->takeBytes();
        } else {
            // A WebSocket read borrows the receive buffer; the relay queue needs ownership.
            rawBytes.assign(incoming->text());
        }
        incoming.reset();
        if (!(co_await forwardToSession(context.worker(), state, std::move(decoded->message), std::move(rawBytes), decoded->omittedPayloadBytes, scope.token()))) {
            break;
        }
    }
}
} // namespace detail
template <typename Context, typename Connection, typename Identity>
ruvia::task<void> runDesktopChannel(Context& context, Connection& socket, const Identity& identity, std::optional<wire::ChannelPurpose> expectedPurpose = std::nullopt) {
    detail::ChannelState state;
    co_await runTaskScope(
        context.worker(),
        [&](ruvia::task_scope& scope) -> ruvia::task<void> {
            scope.spawn(detail::watchChannel(context, socket, state, scope));
            try {
                co_await detail::exchangeChannel(context, socket, identity, state, scope, expectedPurpose);
            } catch (const std::exception&) {
                if (state.session) {
                    detail::closeChannelSession(state, DesktopCloseReason::kReadFailed);
                }
            }
            if (state.session) {
                detail::closeChannelSession(state, DesktopCloseReason::kPeerClosed);
            }
            socket.abort();
        },
        [&] {
            if (state.session) {
                detail::closeChannelSession(state, DesktopCloseReason::kReadFailed);
            }
            socket.abort();
        });
    if (state.authorization) {
        auto& runtime = context.template worker_state<ServerRuntime>();
        if (state.owner || !state.endpoint) {
            try {
                (void)co_await runtime.sessions.close(ruvia::db(context), state.authorization->userId, state.authorization->sessionId, SessionEnd::kFailure);
            } catch (const std::exception&) {
                // A later permission check, reconnect or gateway recovery closes the persisted session.
            }
        }
        if (state.owner) {
            postToWebWorker(state.sessionWorker, runtime, [sessionId = state.authorization->sessionId](ServerRuntime& targetRuntime) {
                targetRuntime.desktopSessions.erase(sessionId);
            });
            sendDeviceSessionClose(runtime, state.authorization->deviceId, state.authorization->sessionId, "channel_closed");
        }
    }
}
} // namespace ultraterimal::server
