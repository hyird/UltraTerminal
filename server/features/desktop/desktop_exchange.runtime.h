#pragma once

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "desktop.runtime.h"
#include "features/sessions/channel.runtime.h"

namespace ultraterimal::server {
namespace detail {
struct DesktopChannel {
    using Session = DesktopSession;
    using Endpoint = DesktopEndpoint;
    using Reason = DesktopCloseReason;
    static constexpr auto kKind = wire::DESKTOP;
    static constexpr auto kOpenTimeout = std::chrono::seconds(10);
    static constexpr auto kSessions = &LiveConnections::desktopSessions;

    static auto create(ServerRuntime& runtime, const ruvia::worker_ref& worker) {
        return std::make_shared<Session>(worker, runtime.shared->desktopBudget);
    }
    static auto closeAction(Reason reason, protocol::ChannelSource source, wire::ChannelPurpose purpose) {
        const bool video = purpose == wire::DESKTOP_VIDEO;
        const auto origin = source == protocol::ChannelSource::kAgent
                                ? (video ? DesktopCloseOrigin::kAgentVideo : DesktopCloseOrigin::kAgentInput)
                                : (video ? DesktopCloseOrigin::kBrowserVideo : DesktopCloseOrigin::kBrowserInput);
        return [reason, origin](Session& session) { session.close(reason, origin); };
    }
    static void configureReady(wire::Envelope& message) {
        auto* ready = message.mutable_channel_ready();
        ready->set_desktop_optimization_contract(2);
        ready->set_continuous_frames(true);
        if (ready->purpose() == wire::DESKTOP_INPUT) {
            ready->set_desktop_audio(true);
        }
    }
    static auto measureWrite(const DesktopDelivery& delivery) {
        return [started = ChannelClock::now(), timing = Session::captureWriteTiming(delivery, {})](const ChannelState<DesktopChannel>& state) mutable {
            if (timing.browserVideo) {
                timing.elapsed = ChannelClock::now() - started;
                state.completeOnOwner([timing](Session& session) { session.writeCompleted(timing); });
            }
        };
    }
    static std::optional<ruvia::task<bool>> relay(const ruvia::worker_ref& caller, ChannelState<DesktopChannel>& state, auto& incoming, ruvia::stop_token stop) {
        auto decoded = protocol::decodeMessageForRelay(incoming.text());
        if (!decoded) {
            return std::nullopt;
        }
        std::string rawBytes;
        if constexpr (requires { incoming.takeBytes(); }) {
            rawBytes = incoming.takeBytes();
        } else {
            // WebSocket reads borrow the receive buffer; the relay queue needs ownership.
            rawBytes.assign(incoming.text());
        }
        return forwardToSession(caller, state, std::move(decoded->message), std::move(stop), std::move(rawBytes), decoded->omittedPayloadBytes);
    }
};
} // namespace detail

template <typename Context, typename Connection, typename Identity>
ruvia::task<void> runDesktopChannel(Context& context, Connection& socket, const Identity& identity, std::optional<wire::ChannelPurpose> expectedPurpose = std::nullopt) {
    return detail::runChannel<detail::DesktopChannel>(context, socket, identity, expectedPurpose);
}
} // namespace ultraterimal::server
