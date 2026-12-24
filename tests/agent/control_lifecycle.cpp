#include <asio/awaitable.hpp>
#include <chrono>
#include <exception>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

#include <ruvia/asio_bridge.h>
#include <ruvia/worker_pool.h>
#include <ruvia/worker_timer.h>

#include "features/connection/control_actions.runtime.h"
#include "features/connection/control_sessions.runtime.h"

namespace {
using namespace ultraterimal;
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

ruvia::task<bool> waitForCancel(ruvia::event_loop_ref target, ruvia::stop_token token) {
    const auto status = co_await ruvia::sleep_until(target.worker(), std::chrono::steady_clock::time_point::max(), token);
    co_return status == ruvia::sleep_status::cancelled;
}

ruvia::task<void> exercise(ruvia::worker_pool& pool) {
    using agent::ControlTask;
    auto owner = pool.loop(0);
    auto target = pool.loop(1);
    bool disconnected = false;
    std::size_t completed = 0;
    agent::ControlTasks tasks(owner, &pool, [&] { disconnected = true; });
    agent::ControlSendQueue replies(owner.worker());
    const agent::ConnectionConfig config;
    const std::filesystem::path executable;
    constexpr std::size_t transfers = 65;
    constexpr std::size_t terminals = 17;
    const auto start = [&] { return ruvia::as_awaitable(waitForCancel(target, tasks.token())); };
    const auto done = [&](std::exception_ptr failure, bool cancelled) {
        if (failure || !cancelled || !owner.worker().is_current()) {
            throw std::runtime_error("Task cancellation or worker affinity lost");
        }
        ++completed;
        wire::Envelope late;
        late.mutable_heartbeat()->set_monotonic_milliseconds(1);
        replies.enqueue(std::move(late));
    };
    std::exception_ptr failure;
    try {
        bool threw = false;
        try {
            (void)tasks.spawn(ControlTask::kBlocking, target, []() -> asio::awaitable<bool> { throw std::runtime_error("initiation failed"); }, done);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        require(threw, "Failed initiation went unnoticed");
        for (std::size_t i = 0; i < transfers; ++i) {
            require(tasks.spawn(ControlTask::kBlocking, target, start, done), "Healthy worker rejected a transfer");
        }
        for (std::size_t i = 0; i < terminals; ++i) {
            require(tasks.spawn(ControlTask::kAsync, target, start, done), "Healthy worker rejected a terminal");
        }
        require(tasks.spawn(ControlTask::kExec, target, start, done), "Transfer pressure blocked an unrelated command");

        // Keep the owner busy in this turn so its actual post queue cannot drain.
        agent::ControlTasks local(owner, nullptr, [&] { disconnected = true; });
        agent::ControlActions actions{local, replies, config, executable};
        while (owner.worker().post([] {}).accepted()) {
        }
        const std::string id(64, 'a');
        wire::Envelope excess;
        excess.mutable_file_transfer_start()->set_transfer_id(id);
        require(actions.handle(excess) && !replies.empty(), "Agent silently discarded excess transfer");
        const auto reply = co_await replies.next();
        const auto rejected = protocol::decodeMessage(reply.value());
        require(rejected && rejected->file_transfer_rejected().transfer_id() == id && rejected->file_transfer_rejected().reason() == wire::FileTransferRejected::BUSY && rejected->sequence() == 2,
                "Incorrect transfer rejected, or rejection sent on a different channel");

        wire::Envelope stat;
        stat.mutable_file_stat_request()->set_request_id(47);
        require(actions.handle(stat) && !replies.empty(), "Saturated worker dropped a metadata request");
        const auto metadata = protocol::decodeMessage((co_await replies.next()).value());
        require(metadata && metadata->file_stat_result().request_id() == 47 && metadata->file_stat_result().error() == wire::FILE_ERROR_BUSY, "Busy metadata reply lost its request identity");

        agent::ControlStatistics statistics;
        agent::AgentLogBuffer logs("test");
        agent::ControlSessions sessions(local, replies, statistics, logs);
        wire::Envelope grant;
        grant.set_session_id(id);
        auto* open = grant.mutable_session_open();
        open->set_kind(wire::SSH);
        open->set_write_control(true);
        auto* channel = open->add_channels();
        channel->set_purpose(wire::SSH_STREAM);
        channel->set_channel_id("terminal");
        channel->set_ticket("ticket");
        for (int attempt = 0; attempt < 2; ++attempt) {
            sessions.open(grant, config, {}, executable, nullptr);
            require(!replies.empty(), "Rejected terminal session was silently discarded");
            const auto refusal = protocol::decodeMessage((co_await replies.next()).value());
            require(refusal && refusal->session_id() == id && refusal->session_error().code() == "device_busy", "Rejected grant left an active session behind");
        }
    } catch (...) {
        failure = std::current_exception();
    }
    replies.close();
    tasks.cancel();
    co_await tasks.join();
    if (failure) {
        std::rethrow_exception(failure);
    }
    require(!disconnected && completed == transfers + terminals + 1, "Join returned before all cancelled workers completed");
    require(!tasks.available(ControlTask::kExec) && replies.empty() && !(co_await replies.next()), "Closed connection accepted late work");
    // This pool deliberately has no blocking service: credential loading
    // fails after task admission, before a dedicated stream can send hello.
    agent::ControlTasks setup(owner, &pool, [&] { disconnected = true; });
    agent::ControlSendQueue setupReplies(owner.worker());
    agent::ControlActions setupActions{setup, setupReplies, config, executable};
    wire::Envelope open;
    auto* request = open.mutable_file_transfer_start();
    const std::string failedId(64, 'b');
    request->set_transfer_id(failedId);
    request->set_direction(wire::FileTransferStart::DOWNLOAD);
    request->set_path("file.bin");
    require(setupActions.handle(open), "Transfer setup not handled");
    co_await setup.join();
    require(!setupReplies.empty(), "Failure before transfer hello silently timed out");
    const auto failed = protocol::decodeMessage((co_await setupReplies.next()).value());
    require(failed && failed->file_transfer_rejected().transfer_id() == failedId && failed->file_transfer_rejected().reason() == wire::FileTransferRejected::SETUP_FAILED && setupReplies.empty(),
            "Setup failure lost its identity or was mislabeled as overload");

    agent::ControlSendQueue next(owner.worker());
    wire::Envelope heartbeat;
    heartbeat.mutable_heartbeat()->set_monotonic_milliseconds(10);
    next.enqueue(std::move(heartbeat));
    const auto first = protocol::decodeMessage((co_await next.next()).value());
    require(first && first->sequence() == 2 && first->heartbeat().monotonic_milliseconds() == 10, "New connection inherited stale reply state");
}
} // namespace

int main() {
    try {
        ruvia::worker_pool pool({.loop_count_ = 2, .io_policy_ = ruvia::worker_io_policy::synchronized, .blocking_pool_ = nullptr});
        pool.start();
        auto root = pool.loop(0).submit(exercise(pool)).take_value();
        std::move(root).take_value();
        pool.join();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
