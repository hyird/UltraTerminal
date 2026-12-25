#include <array>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iostream>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <ruvia/task_group.h>
#include <ruvia/worker_pool.h>

#include "features/connection/connection.config.h"
#include "features/update/delivery.runtime.h"
#include "platform/update_journal.transport.h"

namespace {
using namespace ultraterimal;
using Result = wire::AgentUpdateResult;
using agent::UpdateJournal;
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
struct Directory {
    std::filesystem::path root = std::filesystem::temp_directory_path() / ("ultraterimal-updates-" + std::to_string(std::random_device{}()));
    Directory() { require(std::filesystem::create_directory(root), "Cannot create update fixture"); }
    ~Directory() {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
    }
};
wire::AgentUpdate request(char id) {
    wire::AgentUpdate update;
    update.set_operation_id(std::string(64, id));
    update.set_version("0.0.1"); // Older than the installed agent: launch is never allowed.
    update.set_size(4);
    update.set_sha256(std::string(64, 'c'));
    return update;
}

void exerciseJournal(const std::filesystem::path& directory) {
    const auto first = request('a');
    const auto other = request('b');
    const auto& id = first.operation_id();
    UpdateJournal journal(directory);
    require(journal.reserve(first), "Initial admission failed");
    require(journal.launchRequest().value().operation_id() == id, "Updater could not recover the reserved operation ID");
    require(!journal.reserve(first) && journal.pending().results.empty(), "Replayed command conflicted with its own outstanding operation");
    require(!journal.acknowledge(id) && journal.pending().running, "An early ACK erased a running operation");
    require(!journal.reserve(other), "Concurrent command replaced active updater");
    auto busy = journal.pending();
    require(busy.running && busy.results.size() == 1 && busy.results.front().operation_id() == other.operation_id() &&
                busy.results.front().status() == Result::BUSY,
            "Busy reply not retained separately");
    journal.finish(id, 3010);
    require(!journal.launchRequest(), "Completed operation was still eligible to run");
    bool refusedOverwrite = false;
    try {
        journal.finish(id, 13);
    } catch (const std::exception&) {
        refusedOverwrite = true;
    }
    UpdateJournal restarted(directory);
    require(refusedOverwrite && restarted.acknowledge(other.operation_id()) && !restarted.acknowledge(other.operation_id()), "Duplicate outcome or ACK accepted");
    const auto pending = restarted.pending();
    require(!pending.running && pending.results.size() == 1 && pending.results.front().operation_id() == id &&
                pending.results.front().status() == Result::COMPLETED && pending.results.front().exit_code() == 3010,
            "Restart or unrelated ACK destroyed the MSI success outcome");
    require(!restarted.reserve(other), "Unacknowledged result overwritten by new operation");
    require(restarted.acknowledge(id) && restarted.acknowledge(other.operation_id()) && restarted.pending().results.empty(), "Final outcomes not retired independently");
    require(restarted.reserve(other), "Matching ACK did not restore admission");
    restarted.finish(other.operation_id(), 13);
}

ruvia::task<void> exerciseDelivery(ruvia::event_loop_ref loop, std::filesystem::path executable, Result expected, bool acknowledge) {
    agent::AgentLogBuffer logs("update-test");
    agent::ControlSendQueue replies(loop.worker());
    const agent::ConnectionConfig config;
    agent::UpdateDelivery delivery(loop, executable, config, replies, logs);
    ruvia::task_group work(loop.worker());
    work.spawn(delivery.run());
    std::exception_ptr failure;
    try {
        const auto raw = co_await replies.next();
        const auto message = protocol::decodeMessage(raw.value());
        require(message && message->agent_update_result().operation_id() == expected.operation_id() && message->agent_update_result().status() == expected.status() &&
                    message->agent_update_result().exit_code() == expected.exit_code(),
                "Final result did not replay independently of log delivery");
        if (acknowledge) {
            wire::Envelope ack;
            ack.mutable_agent_update_ack()->set_operation_id(expected.operation_id());
            delivery.receive(std::move(ack));
            wire::Envelope command;
            *command.mutable_agent_update() = request('d');
            delivery.receive(std::move(command));
            const auto next = co_await replies.next();
            const auto result = protocol::decodeMessage(next.value());
            require(result && result->agent_update_result().operation_id() == request('d').operation_id() &&
                        result->agent_update_result().status() == Result::FAILED && result->agent_update_result().exit_code() != 0,
                    "Failed launch was lost, marked STARTED, or blocked by an acknowledged outcome");
        }
    } catch (...) {
        failure = std::current_exception();
    }
    replies.close();
    delivery.cancel();
    co_await work.join();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

ruvia::task<void> exerciseDownloadFailure(ruvia::event_loop_ref loop, std::filesystem::path executable, bool disconnect) {
    agent::AgentLogBuffer logs("update-test");
    agent::ControlSendQueue replies(loop.worker());
    agent::ConnectionConfig config;
    config.credentialFile = executable.parent_path() / "missing.credential";
    agent::UpdateDelivery delivery(loop, executable, config, replies, logs);
    ruvia::task_group work(loop.worker());
    work.spawn(delivery.run());
    wire::Envelope command;
    *command.mutable_agent_update() = request('f');
    command.mutable_agent_update()->set_version("42.0.0");
    delivery.receive(std::move(command));
    const auto first = co_await replies.next();
    const auto started = protocol::decodeMessage(first.value());
    const bool admitted = started && started->agent_update_result().status() == Result::STARTED && started->agent_update_result().operation_id() == request('f').operation_id();
    bool reported = false;
    if (!disconnect && admitted) {
        const auto next = co_await replies.next();
        const auto failed = protocol::decodeMessage(next.value());
        reported = failed && failed->agent_update_result().status() == Result::FAILED && failed->agent_update_result().operation_id() == request('f').operation_id();
    }
    replies.close();
    delivery.cancel();
    co_await work.join();
    require(admitted && (disconnect || reported), "Missing service credential was not reported after admission");
}

void exerciseReplay(ruvia::event_loop_ref loop, const std::filesystem::path& root, const std::string& id, Result::Status status, std::uint32_t code) {
    Result expected;
    expected.set_operation_id(id);
    expected.set_status(status);
    expected.set_exit_code(code);
    for (const bool acknowledge : {false, true}) {
        auto task = loop.submit(exerciseDelivery(loop, root / "agent", expected, acknowledge)).take_value();
        std::move(task).take_value();
    }
    UpdateJournal journal(root / ".update");
    const auto remaining = journal.pending();
    const auto next = request('d');
    require(remaining.results.size() == 1 && remaining.results.front().operation_id() == next.operation_id(), "Unexpected outcome after reconnect");
    require(journal.acknowledge(next.operation_id()) && journal.pending().results.empty(), "An ACKed result returned after the next operation");
}
} // namespace

int main() {
    try {
        Directory fixture;
        exerciseJournal(fixture.root / ".update");
        ruvia::worker_pool pool({.loop_count_ = 1});
        pool.start();
        auto loop = pool.loop(0);
        exerciseReplay(loop, fixture.root, request('b').operation_id(), Result::FAILED, 13);
        for (bool disconnect : {false, true}) {
            Directory target;
            auto task = loop.submit(exerciseDownloadFailure(loop, target.root / "agent", disconnect)).take_value();
            std::move(task).take_value();
            UpdateJournal journal(target.root / ".update");
            const auto pending = journal.pending();
            require(!pending.running && pending.results.size() == 1 && pending.results.front().operation_id() == request('f').operation_id() &&
                        pending.results.front().status() == Result::FAILED && pending.results.front().exit_code() == 13 && !journal.launchRequest(),
                    "Cancelled or failed download left a live reservation or lost its failure on reconnect");
        }
        pool.join();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
