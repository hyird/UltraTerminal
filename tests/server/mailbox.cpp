#include <chrono>
#include <future>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <utility>

#include <ruvia/worker_pool.h>

#include "common/worker_rpc.h"
#include "config/server.runtime.h"

namespace {
using namespace std::chrono_literals;
using namespace ultraterimal::server;
void require(bool ok, const char* message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}
ruvia::task<void> exercise(ruvia::worker_ref owner, ruvia::worker_ref peer) {
    Mailbox<std::unique_ptr<int>> queue(owner, 2);
    auto payload = std::make_unique<int>(3);
    require(queue.push(std::make_unique<int>(1)) && queue.push(std::make_unique<int>(2)) && !queue.push(std::move(payload)) && payload, "Full queue consumed a rejected payload");
    require(!(co_await queue.send(std::make_unique<int>(4), {.timeout_ = 1ms})), "Full queue ignored writer timeout");
    require(*(co_await queue.receive()).take_value() == 1 && queue.push(std::move(payload)), "Queue did not restore a slot");
    queue.close();
    require(*(co_await queue.receive()).take_value() == 2 && *(co_await queue.receive()).take_value() == 3 && (co_await queue.receive()).status() == ruvia::wait_status::closed, "Closed stream lost accepted data or reordered wraparound");

    // A handshake may retire an empty endpoint, but it must not lose an
    // accepted result or close the stream that delivered the first frame.
    const ruvia::operation_options expired{.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::now())};
    Mailbox<int> opening(owner);
    const auto late = opening.reply();
    require((co_await opening.receive(expired, MailboxTimeout::kCloseIfEmpty)).status() == ruvia::wait_status::timed_out && !late.complete(1), "Timed-out handshake still accepted a late reply");
    Mailbox<int> stream(owner);
    require(stream.push(1) && (co_await stream.receive(expired, MailboxTimeout::kCloseIfEmpty)).take_value() == 1 && stream.push(2), "An accepted first frame lost its live stream at the deadline");
    Mailbox<int> refused(owner);
    require(refused.reply().complete(3) && (co_await refused.receive(expired, MailboxTimeout::kCloseIfEmpty)).take_value() == 3, "A queued refusal was replaced by a timeout");

    Mailbox<int> incoming(owner);
    require((co_await incoming.receive({.timeout_ = 1ms})).status() == ruvia::wait_status::timed_out, "Read timeout did not detach receiver");
    ruvia::stop_source stop;
    require(owner.post([&stop] { stop.request_stop(); }).accepted(), "Cancel admission");
    require((co_await incoming.receive({.stop_token_ = stop.token()})).status() == ruvia::wait_status::cancelled, "Suspended read did not observe cancellation");
    require(incoming.push(42) && (co_await incoming.receive({.stop_token_ = stop.token()})).status() == ruvia::wait_status::cancelled, "Pre-cancelled read consumed data");
    require((co_await incoming.receive()).take_value() == 42, "Cancellation corrupted the next read");
    require(owner.post([&incoming, peer] {
                     if (!peer.post([&incoming] { (void)incoming.push(11); }).accepted()) {
                         incoming.close();
                     }
                 })
                .accepted(),
            "Cross-worker send admission");
    require((co_await incoming.receive({.timeout_ = 2s})).take_value() == 11 && owner.is_current(), "Cross-worker delivery did not resume the owner");
    require(incoming.push(1), "Backpressure setup failed");
    require(owner.post([&incoming] { incoming.discard(); }).accepted(), "Discard admission");
    require(!(co_await incoming.send(2)) && !(co_await incoming.receive()).has_value(), "Discard failed to unblock writer or retained discarded data");

    const auto retired = [&] {
        Mailbox<int> temporary(owner);
        return temporary.reply();
    }();
    require(!retired.complete(1), "Retired receiver accepted a late reply");
    auto [guard, receiver] = workerReply<int>(owner);
    require(peer.post([reply = std::move(guard)]() mutable {
                    WorkerRpcOutcome<int> out;
                    out.value = 123;
                    (void)reply.answer(std::move(out));
                })
                .accepted(),
            "RPC admission");
    const auto response = co_await awaitWorkerCall(receiver, {.timeout_ = 2s});
    require(response && *response == 123 && owner.is_current(), "RPC result lost after cross-worker handoff");
    auto abandoned = [&] {
        auto [unused, reply] = workerReply<int>(owner);
        return std::move(reply);
    }();
    const auto aborted = co_await awaitWorkerCall(abandoned);
    require(!aborted && aborted.error() == DispatchError::kInterrupted, "Discarded RPC became a successful empty result");
    ServerRuntime local(ServerConfig{});
    const auto unavailable = co_await callOnWebWorker<bool>(owner, local, {}, [](ServerRuntime&) { return false; });
    require(!unavailable && unavailable.error() == DispatchError::kStopping, "Missing worker reported an offline device");
}

ruvia::task<ruvia::wait_status> waitForShutdown(ruvia::worker_ref owner, std::promise<void>& ready) {
    Mailbox<int> inbox(owner);
    require(owner.post([&ready] { ready.set_value(); }).accepted(), "Shutdown barrier admission");
    co_return (co_await inbox.receive()).status();
}
} // namespace
int main() {
    try {
        ruvia::worker_pool pool({.loop_count_ = 2});
        pool.start();
        const auto loop = pool.loop(0);
        const auto peer = pool.loop(1);
        loop.submit(exercise(loop.worker(), peer.worker())).take_value().take_value();
        std::promise<void> ready;
        auto shutdown = loop.submit(waitForShutdown(loop.worker(), ready)).take_value();
        ready.get_future().get();
        pool.request_stop();
        require(std::move(shutdown).take_value() == ruvia::wait_status::worker_stopping, "Shutdown did not wake suspended receiver");
        pool.join();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
