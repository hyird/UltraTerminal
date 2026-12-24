#pragma once

#include <chrono>
#include <memory>
#include <optional>
#include <utility>

#include "features/sessions/channel.runtime.h"
#include "terminal.runtime.h"

namespace ultraterimal::server {
namespace detail {
struct TerminalChannel {
    using Session = TerminalSession;
    using Endpoint = TerminalEndpoint;
    using Reason = TerminalCloseReason;
    static constexpr auto kKind = wire::SSH;
    static constexpr auto kOpenTimeout = std::chrono::seconds(15);
    static constexpr auto kSessions = &LiveConnections::terminalSessions;

    static auto create(ServerRuntime&, const ruvia::worker_ref& worker) {
        return std::make_shared<Session>(worker);
    }
    static auto closeAction(Reason reason, protocol::ChannelSource, wire::ChannelPurpose) {
        return [reason](Session& session) { session.close(reason); };
    }
    static std::optional<ruvia::task<bool>> relay(const ruvia::worker_ref& caller, ChannelState<TerminalChannel>& state, auto& incoming, ruvia::stop_token stop) {
        auto message = protocol::decodeMessage(incoming.text());
        if (!message) {
            return std::nullopt;
        }
        return forwardToSession(caller, state, std::move(*message), std::move(stop));
    }
};
} // namespace detail

template <typename Context, typename Connection, typename Identity>
ruvia::task<void> runTerminalChannel(Context& context, Connection& socket, const Identity& identity) {
    return detail::runChannel<detail::TerminalChannel>(context, socket, identity);
}
} // namespace ultraterimal::server
