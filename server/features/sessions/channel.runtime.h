#pragma once

#include <chrono>
#include <concepts>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>

#include <ruvia/db_installer.h>
#include <ruvia/task.h>
#include <ruvia/task_group.h>
#include <ruvia/web_worker.h>
#include <ruvia/worker_timer.h>

#include "common/log.h"
#include "common/task_group.h"
#include "common/worker_rpc.h"
#include "config/server.runtime.h"
#include "features/control/device_dispatch.runtime.h"
#include "modules/identity/identity.service.h"
#include "ultraterimal/protocol/message.protocol.h"

namespace ultraterimal::server::detail {
using ChannelClock = std::chrono::steady_clock;
enum class ChannelWatch { kWait,
                          kSetupTimeout,
                          kClosed,
                          kPaired,
                          kAuthorize };

// Called only on the session worker. Publish a new session only after attach returns:
// construction or attachment failure must not leave an entry behind.
template <typename Channel, typename Create>
auto attachChannel(LiveConnections& live, const ChannelAuthorization& auth, protocol::ChannelSource source, const ruvia::worker_ref& ioWorker, Create create) {
    auto& sessions = live.*Channel::kSessions;
    const auto found = sessions.find(auth.sessionId);
    const bool creator = found == sessions.end();
    auto session = creator ? create() : found->second;
    auto endpoint = session->attach(auth, source, ioWorker);
    if (creator) {
        sessions.emplace(auth.sessionId, session);
    }
    return std::tuple{std::move(session), std::move(endpoint), creator};
}

template <typename Channel>
void eraseChannel(LiveConnections& live, const std::string& id, const typename Channel::Session& session) {
    auto& sessions = live.*Channel::kSessions;
    if (const auto found = sessions.find(id); found != sessions.end() && found->second.get() == &session) {
        sessions.erase(found);
    }
}

// Only the socket's task group accesses this state. Cross-worker callbacks own
// their inputs and never borrow the request, group, or a remote ServerRuntime.
template <typename Channel>
struct ChannelState {
    using Session = typename Channel::Session;
    using Reason = typename Channel::Reason;

    protocol::ChannelSource source = protocol::ChannelSource::kBrowser;
    std::optional<ChannelAuthorization> authorization;
    ruvia::web_worker_ref sessionWorker;
    ConnectionOwner owner;
    std::shared_ptr<Session> session;
    std::shared_ptr<typename Channel::Endpoint> endpoint;
    bool creator = false;
    bool closing = false;
    ChannelClock::time_point nextAuthorization = ChannelClock::now();
    ChannelClock::time_point deadline = nextAuthorization + Channel::kOpenTimeout;

    void attached(ChannelClock::time_point now) {
        deadline = now + std::chrono::seconds(60);
    }
    void authorized(ChannelClock::time_point now) {
        nextAuthorization = now + std::chrono::seconds(5);
    }
    ChannelWatch watch(ChannelClock::time_point now) const {
        if (session && session->closed()) {
            return ChannelWatch::kClosed;
        }
        const bool ready = session && session->ready();
        if (!ready && now >= deadline) {
            return ChannelWatch::kSetupTimeout;
        }
        if (!creator) {
            return ready ? ChannelWatch::kPaired : ChannelWatch::kWait;
        }
        return now >= nextAuthorization ? ChannelWatch::kAuthorize : ChannelWatch::kWait;
    }

    void completeOnOwner(auto complete) const {
        if (owner.worker.is_current()) {
            complete(*session);
        } else if (!owner.worker.defer_completion([session = session, complete = std::move(complete)] { complete(*session); })) {
            // The execution context has detached. Its registry must never be touched here.
            log::warn("session_worker_detached session_id={}", authorization->sessionId);
        }
    }
    void close(Reason reason) {
        if (session && !std::exchange(closing, true) && !session->closed()) {
            completeOnOwner(Channel::closeAction(reason, source, authorization->purpose));
        }
    }
    void releaseRegistration() const {
        if (creator) {
            completeOnOwner([live = owner.live, id = authorization->sessionId](Session& registered) {
                if (auto connections = live.lock()) {
                    eraseChannel<Channel>(*connections, id, registered);
                }
            });
        }
    }
};

template <typename Channel, typename... Payload>
ruvia::task<bool> forwardToSession(const ruvia::worker_ref& caller, ChannelState<Channel>& state, wire::Envelope message, ruvia::stop_token stop, Payload... payload) {
    if (state.owner.worker.is_current()) {
        co_return co_await state.session->forward(state.endpoint, std::move(message), std::move(stop), std::move(payload)...);
    }
    auto posted = postWorkerCall<bool>(caller, state.sessionWorker, [session = state.session, endpoint = state.endpoint, message = std::move(message), stop, ... payload = std::move(payload)](ServerRuntime&) mutable {
        return session->forward(std::move(endpoint), std::move(message), std::move(stop), std::move(payload)...);
    });
    if (!posted) {
        co_return false;
    }
    const auto forwarded = co_await awaitWorkerCall(*posted, {.stop_token_ = std::move(stop)});
    co_return forwarded.value_or(false);
}

template <typename Connection, typename Channel>
ruvia::task<void> writeChannel(Connection& socket, ChannelState<Channel>& state, ruvia::task_group& group) {
    using Reason = typename Channel::Reason;
    try {
        while (!group.stop_requested()) {
            auto delivery = co_await state.endpoint->receive(group.token());
            if (group.stop_requested()) {
                break;
            }
            if (!delivery || state.session->closed()) {
                if (!state.session->closed()) {
                    state.close(Reason::kQueueClosed);
                }
                break;
            }
            if (delivery->ready()) {
                wire::Envelope ready;
                ready.set_protocol_version(protocol::kVersion);
                ready.set_sequence(1);
                ready.set_session_id(state.authorization->sessionId);
                ready.set_channel_id(state.authorization->channelId);
                ready.mutable_channel_ready()->set_purpose(state.authorization->purpose);
                if constexpr (requires { Channel::configureReady(ready); }) {
                    Channel::configureReady(ready);
                }
                auto bytes = protocol::encodeMessageValidated(ready);
                if (!bytes) {
                    throw std::runtime_error("Invalid channel readiness");
                }
                co_await socket.binary(std::move(*bytes));
            } else if constexpr (requires { Channel::measureWrite(*delivery); }) {
                auto finish = Channel::measureWrite(*delivery);
                co_await socket.binary(delivery->takeBytes());
                finish(state);
            } else {
                co_await socket.binary(delivery->takeBytes());
            }
        }
    } catch (const std::exception&) {
        state.close(Reason::kWriteFailed);
    }
    group.request_stop();
    socket.abort();
}

template <typename Context, typename Connection, typename Channel>
ruvia::task<void> watchChannel(Context& context, Connection& socket, ChannelState<Channel>& state, ruvia::task_group& group) {
    using Reason = typename Channel::Reason;
    auto nextHealth = ChannelClock::now() + std::chrono::seconds(30);
    try {
        while (co_await ruvia::sleep_for(context.worker(), std::chrono::seconds(1), group.token()) == ruvia::sleep_status::elapsed) {
            const auto now = ChannelClock::now();
            const auto action = state.watch(now);
            if (action == ChannelWatch::kPaired) {
                co_return;
            }
            if (action == ChannelWatch::kSetupTimeout || action == ChannelWatch::kClosed) {
                if (action == ChannelWatch::kSetupTimeout) {
                    state.close(Reason::kSetupTimeout);
                }
                group.request_stop();
                socket.abort();
                co_return;
            }
            if constexpr (requires { state.session->logHealth(); }) {
                if (state.creator && now >= nextHealth) {
                    state.completeOnOwner([](auto& session) { session.logHealth(); });
                    nextHealth = now + std::chrono::seconds(30);
                }
            }
            if (action == ChannelWatch::kAuthorize) {
                auto& sessions = context.template worker_state<ServerRuntime>().sessions;
                const auto& auth = *state.authorization;
                if (!(co_await sessions.authorized(ruvia::db(context), auth.sessionId))) {
                    (void)co_await sessions.close(ruvia::db(context), auth.userId, auth.sessionId, SessionEnd::kPermissionRevoked);
                    state.close(Reason::kPermissionRevoked);
                    group.request_stop();
                    socket.abort();
                    co_return;
                }
                state.authorized(ChannelClock::now());
            }
        }
    } catch (const std::exception&) {
        state.close(Reason::kAuthorizationCheckFailed);
        group.request_stop();
        socket.abort();
    }
}

template <typename Context, typename Connection, typename Identity, typename Channel>
ruvia::task<void> exchangeChannel(Context& context, Connection& socket, const Identity& identity, ChannelState<Channel>& state, ruvia::task_group& group, std::optional<wire::ChannelPurpose> expectedPurpose) {
    using Reason = typename Channel::Reason;
    auto& runtime = context.template worker_state<ServerRuntime>();
    {
        auto first = co_await socket.read();
        if (group.stop_requested() || !first || !first->is_binary() || first->text().size() > protocol::kMaximumControlBytes) {
            co_return;
        }
        auto open = protocol::decodeMessage(first->text());
        first.reset();
        if (!open || !open->has_channel_open() || open->sequence() != 1 || open->generation() || open->frame_id() || open->base_frame_id()) {
            co_return;
        }
        const auto purpose = open->channel_open().purpose();
        if (!protocol::purposeMatches(Channel::kKind, purpose) || (expectedPurpose && purpose != *expectedPurpose)) {
            co_return;
        }
        if constexpr (std::same_as<Identity, UserIdentity>) {
            state.authorization = co_await runtime.sessions.consumeBrowser(ruvia::db(context), identity, open->session_id(), open->channel_id(), purpose, open->channel_open().ticket());
        } else {
            state.source = protocol::ChannelSource::kAgent;
            state.authorization = co_await runtime.sessions.consumeAgent(ruvia::db(context), identity, open->session_id(), open->channel_id(), purpose, open->channel_open().ticket());
        }
    } // Drop the bearer ticket before crossing workers.
    if (!state.authorization || group.stop_requested()) {
        co_return;
    }
    state.sessionWorker = resolveWebWorker(state.authorization->sessionId);
    if (!state.sessionWorker.valid()) {
        co_return;
    }
    state.owner = runtime.shared->owner(state.sessionWorker.id());
    auto attach = [auth = *state.authorization, source = state.source, ioWorker = context.worker()](ServerRuntime& target, const ruvia::worker_ref& worker) {
        return attachChannel<Channel>(*target.live, auth, source, ioWorker, [&] { return Channel::create(target, worker); });
    };
    auto rollback = [id = state.authorization->sessionId](ServerRuntime& target, const std::shared_ptr<typename Channel::Session>& created) {
        eraseChannel<Channel>(*target.live, id, *created);
        created->close(Reason::kQueueClosed);
    };
    auto attached = co_await attachSessionOnWebWorker<typename Channel::Session, typename Channel::Endpoint>(context.worker(), runtime, state.sessionWorker, std::move(attach), std::move(rollback));
    if (!attached) {
        co_return;
    }
    std::tie(state.session, state.endpoint, state.creator) = std::move(*attached);
    if (group.stop_requested()) {
        state.close(Reason::kSetupTimeout);
        co_return;
    }
    if (!state.endpoint) {
        state.close(Reason::kAttachRejected);
        co_return;
    }
    state.attached(ChannelClock::now());
    group.spawn(writeChannel(socket, state, group));
    const auto& groupWorker = context.worker();
    while (!group.stop_requested()) {
        auto incoming = co_await socket.read();
        if (!incoming || group.stop_requested()) {
            break;
        }
        if (!incoming->is_binary()) {
            state.close(Reason::kPeerNonBinary);
            break;
        }
        auto relay = Channel::relay(groupWorker, state, *incoming, group.token());
        incoming.reset();
        if (!relay) {
            state.close(Reason::kMalformedMessage);
            break;
        }
        if (!(co_await std::move(*relay))) {
            break;
        }
    }
}

template <typename Channel, typename Context, typename Connection, typename Identity>
ruvia::task<void> runChannel(Context& context, Connection& socket, const Identity& identity, std::optional<wire::ChannelPurpose> expectedPurpose = std::nullopt) {
    using Reason = typename Channel::Reason;
    ChannelState<Channel> state;
    std::exception_ptr failure;
    try {
        co_await runTaskGroup(
            context.worker(),
            [&](ruvia::task_group& group) -> ruvia::task<void> {
                group.spawn(watchChannel(context, socket, state, group));
                try {
                    co_await exchangeChannel(context, socket, identity, state, group, expectedPurpose);
                    state.close(Reason::kPeerClosed);
                } catch (const std::exception&) {
                    state.close(Reason::kReadFailed);
                }
                socket.abort();
            },
            [&] {
                state.close(Reason::kReadFailed);
                socket.abort();
            });
    } catch (...) {
        failure = std::current_exception();
    }
    if (state.authorization && (state.creator || !state.endpoint)) {
        auto& runtime = context.template worker_state<ServerRuntime>();
        const auto& auth = *state.authorization;
        try {
            (void)co_await runtime.sessions.close(ruvia::db(context), auth.userId, auth.sessionId, SessionEnd::kFailure);
        } catch (const std::exception&) {
            // A later permission check, reconnect or gateway recovery closes the persisted session.
        }
        if (state.creator) {
            state.releaseRegistration();
            sendDeviceSessionClose(runtime, auth.deviceId, auth.sessionId, "channel_closed");
        }
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
}
} // namespace ultraterimal::server::detail
