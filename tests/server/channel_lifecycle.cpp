#include <chrono>
#include <future>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <tuple>
#include <utility>

#include <ruvia/worker_pool.h>

#include "features/desktop/desktop_exchange.runtime.h"
#include "features/terminal/terminal_exchange.runtime.h"

namespace {
using namespace std::chrono_literals;
using namespace ultraterimal;
using namespace ultraterimal::server::detail;

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

ruvia::task<void> exercisePairing(ruvia::worker_ref worker, ruvia::worker_ref other) {
    auto live = std::make_shared<server::LiveConnections>();
    const server::ChannelAuthorization auth{"s", "c", "user", "device", wire::SSH, wire::SSH_STREAM, true};
    try {
        (void)attachChannel<TerminalChannel>(*live, auth, protocol::ChannelSource::kBrowser, worker, [&] {
            return std::make_shared<server::TerminalSession>(other);
        });
        throw std::runtime_error("attachment outside the owner worker was accepted");
    } catch (const std::logic_error&) {
        require(live->terminalSessions.empty(), "failed attachment orphaned a registration");
    }
    auto attach = [&](protocol::ChannelSource source) {
        ChannelState<TerminalChannel> state;
        state.source = source;
        state.authorization = auth;
        state.owner.worker = worker;
        state.owner.live = live;
        std::tie(state.session, state.endpoint, state.creator) = attachChannel<TerminalChannel>(*live, auth, source, worker, [&] {
            return std::make_shared<server::TerminalSession>(worker);
        });
        return state;
    };
    auto browser = attach(protocol::ChannelSource::kBrowser);
    require(browser.creator && browser.endpoint, "first claimant did not own the session");
    const auto now = browser.deadline - 1s;
    browser.attached(now);
    require(browser.watch(now + 1s) == ChannelWatch::kAuthorize, "open timeout survived attachment");
    browser.authorized(now + 2s);
    require(browser.watch(now + 6s) == ChannelWatch::kWait, "authorization repeated too early");
    require(browser.watch(now + 7s) == ChannelWatch::kAuthorize, "authorization was not renewed");
    require(browser.watch(now + 60s) == ChannelWatch::kSetupTimeout, "unpaired session outlived its setup window");

    auto agent = attach(protocol::ChannelSource::kAgent);
    require(!agent.creator && agent.endpoint && agent.session == browser.session, "pairing created a second owner");
    require(agent.watch(now + 60s) == ChannelWatch::kPaired, "paired non-owner retained the watchdog");
    require(browser.watch(now + 60s) == ChannelWatch::kAuthorize, "paired creator stopped checking access");
    agent.close(server::TerminalCloseReason::kPeerClosed);
    agent.releaseRegistration();
    require(browser.watch(now + 60s) == ChannelWatch::kClosed, "peer close left the owner running");
    require(live->terminalSessions.at(auth.sessionId) == browser.session, "peer removed the creator's registration");

    auto replacement = std::make_shared<server::TerminalSession>(worker);
    live->terminalSessions.at(auth.sessionId) = replacement;
    browser.releaseRegistration();
    require(live->terminalSessions.at(auth.sessionId) == replacement, "late teardown erased a replacement session");
    co_return;
}

ruvia::task<void> attachVideo(ChannelState<DesktopChannel>& state, server::LiveConnections& live) {
    state.authorization = server::ChannelAuthorization{"video-session", "video", "user", "device", wire::DESKTOP, wire::DESKTOP_VIDEO, true};
    state.source = protocol::ChannelSource::kAgent;
    std::tie(state.session, state.endpoint, state.creator) = attachChannel<DesktopChannel>(live, *state.authorization, state.source, state.owner.worker, [&] {
        return std::make_shared<server::DesktopSession>(state.owner.worker, std::make_shared<server::DesktopBudget>(1024));
    });
    require(state.creator && state.endpoint, "desktop owner attachment failed");
    co_return;
}

void exerciseSaturatedOwner() {
    ruvia::worker_pool pool({.loop_count_ = 1, .queue_capacity_ = 1});
    pool.start();
    const auto loop = pool.loop(0);
    auto live = std::make_shared<server::LiveConnections>();
    ChannelState<DesktopChannel> state;
    state.owner.worker = loop.worker();
    state.owner.live = live;
    loop.submit(attachVideo(state, *live)).take_value().take_value();
    auto session = state.session;

    // Hold the owner in one turn while filling the bounded business queue. The
    // completion lane must still accept both close and registration cleanup.
    std::promise<void> entered;
    auto started = entered.get_future();
    std::promise<void> release;
    auto blocked = loop.worker().post([entered = std::move(entered), gate = release.get_future()]() mutable {
        entered.set_value();
        gate.wait();
    });
    require(blocked.accepted(), "could not reserve owner turn");
    started.get();
    const auto sample = [session] { session->logHealth(); };
    auto admission = loop.worker().post(sample).status();
    if (admission == ruvia::post_status::accepted) {
        admission = loop.worker().post(sample).status();
    }
    require(admission == ruvia::post_status::queue_full, "owner queue did not saturate");
    state.close(server::DesktopCloseReason::kPermissionRevoked);
    state.close(server::DesktopCloseReason::kPeerClosed);
    state.releaseRegistration();
    state = {};
    require(!session->closed(), "session closed off its owner worker");
    std::promise<void> drained;
    auto finished = drained.get_future();
    require(loop.worker().defer_completion([drained = std::move(drained)]() mutable { drained.set_value(); }), "owner detached before drain");
    release.set_value();
    finished.get();
    pool.join();
    require(session->closed() && session->closeReason() == server::DesktopCloseReason::kPermissionRevoked, "owner lost the first close reason");
    require(session->closeOrigin() == server::DesktopCloseOrigin::kAgentVideo, "owner lost desktop provenance");
    require(live->desktopSessions.empty(), "saturated owner retained a closed session");
}
} // namespace

int main() {
    try {
        ruvia::worker_pool pool({.loop_count_ = 2});
        pool.start();
        const auto loop = pool.loop(0);
        const auto other = pool.loop(1);
        loop.submit(exercisePairing(loop.worker(), other.worker())).take_value().take_value();
        pool.join();
        exerciseSaturatedOwner();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
