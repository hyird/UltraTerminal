#include "delivery.runtime.h"

#include <chrono>
#include <exception>
#include <stdexcept>
#include <utility>

#include <ruvia/blocking_pool.h>

#include "config/version.config.h"
#include "features/connection/deadline.runtime.h"
#include "platform/update_journal.transport.h"
#include "update.runtime.h"

namespace ultraterimal::agent {
namespace {
struct UpdateProgress {
    bool reserved = false;
    UpdateJournal::Pending pending;
};

UpdateProgress advance(const std::filesystem::path& executable, const wire::Envelope* command) {
    UpdateJournal journal(executable.parent_path() / ".update");
    if (command && command->has_agent_update_ack()) {
        journal.acknowledge(command->agent_update_ack().operation_id());
    } else if (command && journal.reserve(command->agent_update())) {
        if (protocol::newerUpdate(command->agent_update(), kAgentVersion)) {
            return {true, {}};
        }
        journal.finish(command->agent_update().operation_id(), 1);
    }
    return {false, journal.pending()};
}
} // namespace

void UpdateDelivery::receive(wire::Envelope message) {
    if (message.has_agent_update_ack() && !sent_.contains(message.agent_update_ack().operation_id())) {
        return; // Stale, unknown, or a premature acknowledgment of STARTED.
    }
    if (inbox_.size() == UpdateJournal::kCapacity) {
        throw std::runtime_error("Update mailbox exhausted");
    }
    inbox_.push_back(std::make_shared<const wire::Envelope>(std::move(message)));
    wake_.notify();
}

ruvia::task<void> UpdateDelivery::run() {
    using namespace std::chrono_literals;
    bool poll = !executable_.empty();
    ScopedDeadline retry;
    auto replayAt = std::chrono::steady_clock::now();
    while (!replies_.closed() && !stop_.stop_requested()) {
        if (inbox_.empty() && !poll) {
            co_await wake_.wait();
            continue;
        }
        poll = false;
        retry.disarm();
        const auto command = inbox_.empty() ? nullptr : inbox_.front();
        if (executable_.empty()) {
            throw std::runtime_error("Updates require an installed agent");
        }
        auto work = ruvia::run_blocking_joined(wake_.worker(), [path = executable_, command] { return advance(path, command.get()); });
        auto outcome = co_await std::move(work);
        if (outcome.status() == ruvia::blocking_status::queue_full) {
            // No command ran. Leave it queued, but let shutdown interrupt backpressure.
            retry.arm(1s, [&] {
                poll = true;
                wake_.notify();
            });
            while (!poll && !replies_.closed() && !stop_.stop_requested()) {
                co_await wake_.wait();
            }
            continue;
        }
        auto progress = std::move(outcome).take_value();
        if (command) {
            inbox_.pop_front();
            if (command->has_agent_update_ack()) {
                sent_.erase(command->agent_update_ack().operation_id());
            }
        }
        if (progress.reserved) {
            std::exception_ptr failure;
            try {
                wire::Envelope response;
                response.mutable_agent_update_result()->set_operation_id(command->agent_update().operation_id());
                response.mutable_agent_update_result()->set_status(wire::AgentUpdateResult::STARTED);
                replies_.enqueue(std::move(response));
                logs_.record(wire::AgentLog::UPDATE_STARTED);
            } catch (...) {
                failure = std::current_exception();
                stop_.request_stop();
            }
            co_await prepareAgentUpdate(loop_, config_, executable_, command, stop_.token());
            if (failure) {
                std::rethrow_exception(failure);
            }
            poll = true;
            continue;
        }
        if (replies_.closed() || stop_.stop_requested()) {
            co_return;
        }
        const auto now = std::chrono::steady_clock::now();
        const bool replay = now >= replayAt;
        for (auto& result : progress.pending.results) {
            const bool first = sent_.insert(result.operation_id()).second;
            if (!first && !replay) {
                continue;
            }
            if (first && result.status() != wire::AgentUpdateResult::BUSY) {
                logs_.record(result.status() == wire::AgentUpdateResult::COMPLETED ? wire::AgentLog::UPDATE_COMPLETED : wire::AgentLog::UPDATE_FAILED, {}, result.exit_code());
            }
            wire::Envelope response;
            *response.mutable_agent_update_result() = std::move(result);
            replies_.enqueue(std::move(response));
        }
        if (replay) {
            replayAt = now + 5s;
        }
        if (progress.pending.running || !progress.pending.results.empty()) {
            retry.arm(progress.pending.running ? 1s : 5s, [&] {
                poll = true;
                wake_.notify();
            });
        }
    }
}
} // namespace ultraterimal::agent
