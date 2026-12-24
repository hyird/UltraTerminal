#include <array>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>

#include <openssl/evp.h>

#include "platform/linux/posix.transport.h"
#include "platform/platform.transport.h"
#endif

#include <ruvia/task_group.h>
#include <ruvia/worker_pool.h>

#include "config/version.config.h"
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

void writeFile(const std::filesystem::path& path, std::string_view bytes) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    output.close();
    require(output.good(), "Cannot stage old updater evidence");
#ifndef _WIN32
    std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
#endif
}

struct LegacyDirectory : Directory {
    const std::filesystem::path directory = root / ".update";
    LegacyDirectory() {
        require(std::filesystem::create_directory(directory), "Cannot create old update directory");
#ifndef _WIN32
        std::filesystem::permissions(directory, std::filesystem::perms::owner_all);
#endif
    }

    void saveRequest(const wire::AgentUpdate& update) const {
        // Fields 1..3 were known to the old agent; it reserialized field 4 unchanged.
        writeFile(directory / "request", update.SerializeAsString());
        std::filesystem::last_write_time(directory / "request", std::filesystem::file_time_type::clock::now() - std::chrono::minutes(1));
    }

    void stage(const wire::AgentUpdate& update) const {
        saveRequest(update);
#ifdef _WIN32
        writeFile(directory / "package.msi", "abc");
#endif
    }
};

wire::AgentUpdate installedUpdate() {
    auto update = request('e');
    update.set_version(agent::kAgentVersion);
#ifdef _WIN32
    update.set_size(3);
    update.set_sha256("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
#else
    const auto executable = agent::agentExecutablePath();
    update.set_size(std::filesystem::file_size(executable));
    std::ifstream file(executable, std::ios::binary);
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> digest(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    require(file && digest && EVP_DigestInit_ex(digest.get(), EVP_sha256(), nullptr) == 1, "Cannot hash running test executable");
    std::array<char, 64 * 1024> buffer;
    while (file.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) || file.gcount()) {
        require(EVP_DigestUpdate(digest.get(), buffer.data(), static_cast<std::size_t>(file.gcount())) == 1, "Cannot hash executable chunk");
    }
    std::array<unsigned char, 32> hash{};
    unsigned size = 0;
    require(file.eof() && !file.bad() && EVP_DigestFinal_ex(digest.get(), hash.data(), &size) == 1 && size == hash.size(), "Incomplete test executable digest");
    std::string hex;
    hex.reserve(hash.size() * 2);
    for (const auto byte : hash) {
        hex.push_back("0123456789abcdef"[byte >> 4]);
        hex.push_back("0123456789abcdef"[byte & 15]);
    }
    update.set_sha256(std::move(hex));
#endif
    return update;
}

void exerciseLegacyJournal(const wire::AgentUpdate& update) {
    LegacyDirectory old;
    old.stage(update);
    const auto& directory = old.directory;
    const auto& id = update.operation_id();
    UpdateJournal journal(directory);
    require(journal.pending().results.empty(), "Version or package alone confirmed an update");
    writeFile(directory / "result", "13");
    std::filesystem::last_write_time(directory / "result", std::filesystem::last_write_time(directory / "request") - std::chrono::minutes(1));
    require(journal.pending().results.empty(), "An earlier failure was attached to a later command");
    std::filesystem::last_write_time(directory / "result", std::filesystem::last_write_time(directory / "request"));
    require(journal.pending().results.empty(), "Indistinguishable request and result timestamps were accepted");
#ifndef _WIN32
    std::filesystem::remove(directory / "result");
    agent::UniqueFd lock(::open((directory / "lock").c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600));
    require(lock && ::flock(lock.get(), LOCK_EX | LOCK_NB) == 0, "Cannot simulate the legacy updater lock");
    const auto waiting = journal.pending();
    require(waiting.running && waiting.results.empty() && !journal.reserve(update), "A live updater lost polling or got a BUSY reply to its own replay");
#endif
    writeFile(directory / "result", "0");
#ifndef _WIN32
    require(journal.pending().results.empty(), "Read an exit code before the updater released its lock");
    lock.reset();
#endif
    writeFile(directory / "result.tmp", "unrelated");
    require(!journal.reserve(update) && !journal.launchRequest(), "Replayed upgrade relaunched before initial journal scan");
    require(!journal.acknowledge(request('a').operation_id()), "Unrelated ACK consumed an old result");
    // Simulate interruption after the first legacy cleanup but before the ACK
    // retires the durable outcome. Replaying must not need the old exit file.
    std::filesystem::remove(directory / "result");
    UpdateJournal restarted(directory);
    const auto pending = restarted.pending();
    require(!pending.running && pending.results.size() == 1 && pending.results.front().operation_id() == id &&
                pending.results.front().status() == Result::COMPLETED && pending.results.front().exit_code() == 0,
            "Installed legacy upgrade did not survive restart as a single durable outcome");
    require(restarted.acknowledge(id) && !restarted.acknowledge(id) && UpdateJournal(directory).pending().results.empty(), "ACK resurrected a migrated upgrade");
    require(std::filesystem::exists(directory / "result.tmp"), "Migration deleted an unrelated file");
#ifdef _WIN32
    require(std::filesystem::exists(directory / "package.msi"), "ACK removed the staged package");
#endif
}

void exerciseInvalidLegacy(const wire::AgentUpdate& update) {
    LegacyDirectory old;
    old.stage(update);
    const auto& directory = old.directory;
    const auto requestPath = directory / "request";
    const auto resultPath = directory / "result";
    UpdateJournal journal(directory);
    for (const auto* code : {"", "-1", "+0", "00", "0\n", "0junk", "4294967296", "10000000000"}) {
        writeFile(resultPath, code);
        require(journal.pending().results.empty(), "Malformed old result was accepted");
    }
    writeFile(resultPath, "0");
    auto mismatch = update;
    mismatch.clear_operation_id();
    old.saveRequest(mismatch);
    require(journal.pending().results.empty(), "Synthesized an ID for a pre-operation request");
    mismatch.set_operation_id(std::string(64, 'z'));
    old.saveRequest(mismatch);
    require(journal.pending().results.empty(), "Invalid operation ID became a journal path");
    mismatch = update;
    mismatch.set_version("0.0.1");
    old.saveRequest(mismatch);
    require(journal.pending().results.empty(), "Different running version was accepted");
    mismatch = update;
    mismatch.set_size(update.size() + 1);
    old.saveRequest(mismatch);
    require(journal.pending().results.empty(), "Package length mismatch was accepted");
    mismatch = update;
    mismatch.mutable_sha256()->front() = update.sha256().front() == '0' ? '1' : '0';
    old.saveRequest(mismatch);
    require(journal.pending().results.empty(), "Different package with the same version and size was accepted");
    writeFile(requestPath, "broken");
    writeFile(resultPath, "0");
    require(journal.pending().results.empty(), "Malformed request yielded a receipt");
    writeFile(requestPath, update.SerializeAsString() + std::string(1024, 'x'));
    writeFile(resultPath, "0");
    require(journal.pending().results.empty(), "Oversized request yielded a receipt");
    old.saveRequest(update);
    std::filesystem::create_hard_link(resultPath, old.root / "unrelated");
    require(journal.pending().results.empty(), "Linked result was trusted");
    std::filesystem::remove(resultPath);
#ifdef _WIN32
    writeFile(resultPath, "0");
    std::filesystem::remove(directory / "package.msi");
    require(journal.pending().results.empty(), "MSI success was accepted without the package");
#else
    std::filesystem::create_symlink(old.root / "unrelated", resultPath);
    require(journal.pending().results.empty(), "Followed a result symlink");
    std::filesystem::remove(resultPath);
    writeFile(resultPath, "0");
    std::filesystem::create_directory_symlink(directory, old.root / "redirected");
    require(UpdateJournal(old.root / "redirected").pending().results.empty(), "Followed an update directory symlink");
    std::filesystem::permissions(directory, std::filesystem::perms::others_write, std::filesystem::perm_options::add);
    require(journal.pending().results.empty(), "Trusted a writable update directory");
    std::filesystem::permissions(directory, std::filesystem::perms::owner_all);
    std::filesystem::rename(requestPath, old.root / "external");
    std::filesystem::create_symlink(old.root / "external", requestPath);
    require(journal.pending().results.empty(), "Followed a request symlink");
#endif
    require(std::filesystem::exists(old.root / "unrelated"), "Rejected receipt deleted unrelated evidence");
    require(journal.reserve(request('a')) && journal.pending().running, "Unusable legacy evidence blocked a new operation");
}

void exerciseLegacyFailure() {
    LegacyDirectory old;
    UpdateJournal journal(old.directory);
    const auto current = request('c');
    const auto legacy = request('e');
    require(journal.reserve(current), "Cannot reserve a new update");
    old.saveRequest(legacy);
    writeFile(old.directory / "result", "13");
    const auto active = journal.pending();
    require(active.running && active.results.empty(), "Legacy failure replaced an active update");
    journal.finish(current.operation_id(), 1);
    const auto sent = journal.pending();
    require(sent.results.size() == 1 && sent.results.front().operation_id() == current.operation_id() && sent.results.front().exit_code() == 1,
            "Legacy failure replaced an unacknowledged result");
    require(!journal.reserve(legacy) && journal.pending().results.size() == 1, "A replay replaced a waiting legacy outcome with BUSY");
    require(journal.acknowledge(current.operation_id()), "Cannot ACK the current operation");
    const auto failed = journal.pending();
    require(failed.results.size() == 1 && failed.results.front().operation_id() == legacy.operation_id() &&
                failed.results.front().status() == Result::FAILED && failed.results.front().exit_code() == 13,
            "A download failure was lost or attached to the wrong operation");
    require(journal.acknowledge(legacy.operation_id()) && journal.pending().results.empty(), "Legacy failure replayed after ACK");
#ifndef _WIN32
    old.saveRequest(request('f'));
    writeFile(old.directory / "result", "3010");
    const auto invalidMsi = journal.pending();
    require(invalidMsi.results.size() == 1 && invalidMsi.results.front().status() == Result::FAILED, "Linux accepted a nonzero MSI exit code as success");
#endif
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
        const auto update = installedUpdate();
        exerciseLegacyJournal(update);
        exerciseInvalidLegacy(update);
        exerciseLegacyFailure();
        Directory fixture;
        exerciseJournal(fixture.root / ".update");
        LegacyDirectory old;
        old.stage(update);
#ifdef _WIN32
        constexpr std::uint32_t code = 3010;
#else
        constexpr std::uint32_t code = 0;
#endif
        writeFile(old.directory / "result", std::to_string(code));
        ruvia::worker_pool pool({.loop_count_ = 1});
        pool.start();
        auto loop = pool.loop(0);
        exerciseReplay(loop, fixture.root, request('b').operation_id(), Result::FAILED, 13);
        exerciseReplay(loop, old.root, update.operation_id(), Result::COMPLETED, code);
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
