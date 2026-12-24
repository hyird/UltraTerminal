#include <chrono>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <ruvia/stop_token.h>
#include <ruvia/worker_pool.h>

#include "features/control/control.runtime.h"
#include "features/file/file.runtime.h"

namespace {
using namespace ultraterimal::server;
using namespace std::chrono_literals;
namespace wire = ultraterimal::wire;
namespace protocol = ultraterimal::protocol;
using Start = wire::FileTransferStart;
using Rejection = wire::FileTransferRejected;

void require(bool ok, const char* message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}

ruvia::task<void> exerciseLegacyBurst(ruvia::worker_ref worker) {
    FileTransferHub hub;
    ControlConnection control(worker);
    control.ready = true;
    control.capabilities.set_file_transfer(true);
    const std::string device = "alice";
    const FileSessionOpenOptions options{Start::UPLOAD, false, 1s, 1ms};
    std::vector<std::shared_ptr<FileTransferBridge>> draining;
    std::string dropped;
    unsigned starts = 0;
    for (unsigned file = 0; file < 9; ++file) {
        const auto name = "part-" + std::to_string(file);
        const auto path = "/tmp/" + name;
        auto opened = co_await hub.open(worker, device, path, options, {}, [&](const std::string& target, Start request, ruvia::stop_token stop) -> ruvia::task<DispatchResult<void>> {
            ++starts;
            require(control.enqueueFileTransfer(std::move(request)), "Control queue rejected the upload");
            const auto bytes = co_await control.receive(stop);
            require(bytes.has_value(), "Control queue lost Start");
            const auto envelope = protocol::decodeMessage(*bytes);
            require(envelope && envelope->has_file_transfer_start(), "Invalid Start on the control connection");
            const auto& start = envelope->file_transfer_start();
            require(target == device && start.direction() == Start::UPLOAD && start.path() == path && !start.overwrite(), "Recovery changed the upload target or overwrite permission");

            // 1.0.75/78 consume Start without Hello or Rejected if eight
            // completed tasks are still waiting for transport shutdown.
            if (draining.size() == 8) {
                dropped = start.transfer_id();
                draining.clear();
                co_return DispatchResult<void>{};
            }
            if (!dropped.empty()) {
                Rejection late;
                late.set_transfer_id(dropped);
                require(start.transfer_id() != dropped && !hub.pair(dropped, device, worker) && !hub.reject(late, device), "The dropped ID survived until redispatch");
            }
            auto agent = hub.pair(start.transfer_id(), target, worker);
            require(agent && !hub.pair(start.transfer_id(), target, worker), "A second socket claimed the recovered ID");
            wire::FileTransferFrame ready;
            ready.mutable_meta()->set_filename(name);
            require(agent->toHttp.push(ready.SerializeAsString()), "The authorized upload could not become ready");
            draining.push_back(std::move(agent));
            co_return DispatchResult<void>{};
        });
        require(opened.status == FileSessionOpenStatus::kOk && opened.meta.filename() == name && opened.lease.bridge == draining.back(), "A sequential upload failed to recover after silent admission loss");
    }
    require(!dropped.empty() && starts == 10, "The burst did not recover with exactly one fresh Start");
}

ruvia::task<void> exerciseMetadataRecovery(ruvia::worker_ref worker) {
    FileTransferHub hub;
    const std::string device = "alice", path = "/tmp/part";
    const FileSessionOpenOptions options{Start::UPLOAD, true, 1ms, 1s};
    std::shared_ptr<FileTransferBridge> stale;
    std::shared_ptr<FileTransferBridge> agent;
    unsigned starts = 0;
    auto opened = co_await hub.open(worker, device, path, options, {}, [&](const std::string& target, Start start, ruvia::stop_token) -> ruvia::task<DispatchResult<void>> {
        ++starts;
        require(start.path() == path && start.overwrite(), "Lost explicit overwrite permission");
        agent = hub.pair(start.transfer_id(), target, worker);
        require(agent != nullptr, "Failed to pair before metadata");
        if (!stale) {
            stale = agent;
        } else {
            wire::FileTransferFrame ready;
            ready.mutable_meta()->set_filename("part");
            require(stale->transferId != agent->transferId && !stale->toHttp.push(ready.SerializeAsString()), "Late metadata reached the replacement upload");
            require(agent->toHttp.push(ready.SerializeAsString()), "Replacement metadata rejected");
        }
        co_return DispatchResult<void>{};
    });
    require(opened.status == FileSessionOpenStatus::kOk && starts == 2 && opened.lease.bridge == agent, "Missing upload metadata did not rebuild the handshake");

    // The successful lease is the only route to the sink, even if the
    // receipt is lost after both 64 KiB chunks and Finish have been sent.
    auto& sender = *opened.lease.bridge->toAgent;
    wire::FileTransferFrame frame;
    frame.mutable_chunk()->set_data(std::string(protocol::kFileTransferChunkBytes, 'a'));
    require(sender.push(frame.SerializeAsString()) && sender.push(frame.SerializeAsString()), "Recovered upload lost its data stream");
    auto* finish = frame.mutable_finish();
    finish->set_success(true);
    finish->set_bytes_transferred(128 * 1024);
    require(sender.push(frame.SerializeAsString()), "Recovered upload lost its commit request");
    agent->close();
    require((co_await stale->toAgent->receive()).status() == ruvia::wait_status::closed, "Old sink received upload data or a commit");
    unsigned commits = 0;
    std::size_t received = 0;
    while (true) {
        const auto message = co_await agent->toAgent->receive();
        if (!message.has_value()) {
            break;
        }
        const auto parsed = protocol::decodeFileTransferFrame(message.value());
        require(parsed && (parsed->has_chunk() || parsed->has_finish()), "Unexpected upload frame");
        if (parsed->has_chunk()) {
            received += parsed->chunk().data().size();
        } else {
            require(parsed->finish().success() && parsed->finish().bytes_transferred() == received, "Commit did not follow the complete upload");
            ++commits;
        }
    }
    require(received == 128 * 1024 && commits == 1 && starts == 2 && !(co_await agent->toHttp.receive()).has_value(), "A lost receipt caused a replay or a false confirmation");
}

ruvia::task<void> exerciseTerminalOutcomes(ruvia::worker_ref worker) {
    FileTransferHub hub;
    const std::string device = "alice", path = "/tmp/part";
    const FileSessionOpenOptions options{Start::UPLOAD, false, 1s, 1ms};
    const auto expect = [&](auto respond, FileSessionOpenStatus status, wire::FileErrorCode error = wire::FILE_ERROR_NONE) -> ruvia::task<void> {
        unsigned starts = 0;
        std::string id;
        auto opened = co_await hub.open(worker, device, path, options, {}, [&](const std::string&, Start start, ruvia::stop_token) -> ruvia::task<DispatchResult<void>> {
            ++starts;
            id = start.transfer_id();
            co_return respond(id);
        });
        require(starts == 1 && !opened.lease.bridge && opened.status == status && opened.agentError == error && !hub.pair(id, device, worker), "An explicit failure was retried, changed, or left claimable");
    };
    for (const auto reason : {Rejection::BUSY, Rejection::SETUP_FAILED}) {
        co_await expect([&](const std::string& id) {
            Rejection rejection;
            rejection.set_transfer_id(id);
            rejection.set_reason(reason);
            require(hub.reject(rejection, device), "Control rejection was ignored");
            return DispatchResult<void>{};
        },
                        reason == Rejection::BUSY ? FileSessionOpenStatus::kDeviceBusy : FileSessionOpenStatus::kAborted);
    }
    co_await expect([](const std::string&) -> DispatchResult<void> { return tl::unexpected(DispatchError::kQueueFull); }, FileSessionOpenStatus::kDispatchFailed);
    co_await expect([](const std::string&) -> DispatchResult<void> { return tl::unexpected(DispatchError::kUnavailable); }, FileSessionOpenStatus::kDeviceUnavailable);

    wire::FileTransferFrame first;
    const auto reply = [&](const std::string& id) {
        auto agent = hub.pair(id, device, worker);
        require(agent && agent->toHttp.push(first.SerializeAsString()), "Could not deliver first frame");
        return DispatchResult<void>{};
    };
    for (const auto error : {wire::FILE_ERROR_ALREADY_EXISTS, wire::FILE_ERROR_BUSY, wire::FILE_ERROR_CANCELLED}) {
        first.mutable_finish()->set_error(error);
        co_await expect(reply, FileSessionOpenStatus::kAgentError, error);
    }
    first.mutable_chunk()->set_data("unexpected");
    co_await expect(reply, FileSessionOpenStatus::kProtocolError);
    first.mutable_meta()->set_filename("part");
    first.mutable_meta()->set_archive_zip(true);
    co_await expect(reply, FileSessionOpenStatus::kProtocolError);

    unsigned starts = 0;
    std::string last;
    const auto silent = [&](const std::string&, Start start, ruvia::stop_token) -> ruvia::task<DispatchResult<void>> {
        ++starts;
        last = start.transfer_id();
        co_return DispatchResult<void>{};
    };
    const auto expired = co_await hub.open(worker, device, path, options, {}, silent);
    require(expired.status == FileSessionOpenStatus::kTimeout && starts == 2 && !hub.pair(last, device, worker), "Silence exhausted neither the attempts nor the last ID");

    ruvia::stop_source stop;
    const FileSessionOpenOptions download{Start::DOWNLOAD, false, 1s, 1s};
    starts = 0;
    const auto cancelled = co_await hub.open(worker, device, path, download, stop.token(), [&](const std::string& target, Start start, ruvia::stop_token token) {
        require(worker.post([&stop] { stop.request_stop(); }).accepted(), "Could not schedule cancellation");
        return silent(target, std::move(start), std::move(token));
    });
    require(cancelled.status == FileSessionOpenStatus::kAborted && starts == 1 && !hub.pair(last, device, worker), "Cancellation restarted or leaked a pending handshake");
    const auto stopped = co_await hub.open(worker, device, path, options, stop.token(), silent);
    require(stopped.status == FileSessionOpenStatus::kAborted && starts == 1, "A pre-cancelled request reached the device");
}

ruvia::task<void> exercise(ruvia::worker_ref worker, ruvia::worker_ref peer) {
    co_await exerciseLegacyBurst(worker);
    co_await exerciseMetadataRecovery(worker);
    co_await exerciseTerminalOutcomes(worker);
    FileTransferHub hub;
    const auto reject = [&](const std::string& id, const std::string& device, Rejection::Reason reason = Rejection::BUSY) {
        Rejection message;
        message.set_transfer_id(id);
        message.set_reason(reason);
        return hub.reject(message, device);
    };
    auto rejected = hub.create("alice", worker, 16);
    require(!reject(rejected->transferId, "bob"), "Another device rejected a transfer");
    require(!hub.pair(rejected->transferId, "bob", peer), "Another device claimed a transfer");
    require(reject(rejected->transferId, "alice"), "Busy rejection ignored");
    require(!reject(rejected->transferId, "alice") && !hub.pair(rejected->transferId, "alice", peer), "Rejected transfer accepted a second outcome");
    const auto busy = co_await rejected->connected.receive();
    require(busy.has_value() && busy.value() == FilePairStatus::kBusy, "Busy rejection became a timeout");
    auto cancelled = hub.create("alice", worker, 16);
    const auto cancelledId = cancelled->transferId;
    {
        FileTransferLease lease(std::move(cancelled));
    }
    require(!hub.pair(cancelledId, "alice", peer) && !reject(cancelledId, "alice"), "Late request claimed cancelled transfer");

    std::vector<std::shared_ptr<FileTransferBridge>> active;
    const std::string device = "alice";
    for (std::size_t n = 0; n < 130; ++n) {
        auto bridge = hub.create(device, worker, 16);
        require(bridge && (co_await bridge->waitForDispatch({})), "Paired transfers consumed handshake slots");
        require(hub.pair(bridge->transferId, device, peer) == bridge, "Could not pair with authorized device");
        require(!hub.pair(bridge->transferId, device, peer) && !reject(bridge->transferId, device, Rejection::SETUP_FAILED), "Late rejection cancelled paired transfer");
        const auto connected = co_await bridge->connected.receive();
        require(connected.has_value() && connected.value() == FilePairStatus::kPaired && bridge->toAgent, "Connected before reverse channel setup");
        active.push_back(std::move(bridge));
    }
    auto& first = *active.front();
    require(first.toHttp.push("finish"), "Final transfer frame rejected");
    first.close();
    first.close();
    const auto final = co_await first.toHttp.receive();
    require(final.has_value() && final.value() == "finish" && !(co_await first.toHttp.receive()).has_value(), "Close did not drain the final frame exactly once");
    std::vector<std::shared_ptr<FileTransferBridge>> pending;
    for (int i = 0; i < 130; ++i) {
        pending.push_back(hub.create(device, worker, 16));
        require(pending.back() != nullptr, "A short burst was rejected instead of backpressured");
    }
    require(!hub.pair(pending.back()->transferId, device, peer), "An undispatched transfer was claimable");
    pending[50]->close();
    pending[0]->close();
    require(reject(pending[1]->transferId, device, Rejection::SETUP_FAILED), "Rejection could not advance pending handshakes");
    const auto failed = co_await pending[1]->connected.receive();
    require(failed.has_value() && failed.value() == FilePairStatus::kSetupFailed, "Failed handshake became a busy refusal or timed out");
    for (std::size_t i = 2; i < pending.size(); ++i) {
        if (i == 50) {
            continue;
        }
        auto& transfer = pending[i];
        require(co_await transfer->waitForDispatch({.timeout_ = std::chrono::seconds(1)}), "Cancelled or paired transfer stranded the next handshake");
        require(hub.pair(transfer->transferId, device, peer) == transfer, "Burst lost a queued request");
    }
    pending.clear();

    // A full opening queue must reject promptly, but neither a different
    // device nor a new request after cancellation inherits its pressure.
    constexpr auto longPath = ultraterimal::protocol::kMaximumFilePathBytes;
    const auto attempts = kNativeHandshakesPerIp + ControlConnection::kQueueBytes / longPath + 1;
    for (std::size_t i = 0; i < attempts; ++i) {
        auto transfer = hub.create(device, worker, longPath);
        if (!transfer) {
            break;
        }
        pending.push_back(std::move(transfer));
    }
    require(!pending.empty() && pending.size() < attempts, "Handshake backlog ignored its byte budget");
    auto independent = hub.create("other", worker, 16);
    require(independent && hub.pair(independent->transferId, "other", peer) == independent, "Busy device stalled another device's handshake");
    ruvia::stop_source stop;
    stop.request_stop();
    require(!(co_await pending.back()->waitForDispatch({.stop_token_ = stop.token()})), "Cancelled dispatch proceeded while lanes were busy");
    pending.pop_back();
    require(hub.create(device, worker, longPath) != nullptr, "Cancelled request leaked its queued byte budget");
    pending.clear();

    const auto abandonedId = active.back()->transferId;
    const std::weak_ptr<FileTransferBridge> abandoned = active.back();
    auto surviving = hub.create("bob", worker, 16);
    active.clear();
    require(abandoned.expired() && !hub.pair(abandonedId, device, peer) && !reject(abandonedId, device), "Abandoned transfer remained claimable");
    require(hub.pair(surviving->transferId, "bob", peer) == surviving, "Clearing one device cancelled another device's transfer");
}
} // namespace
int main() {
    try {
        ruvia::worker_pool pool({.loop_count_ = 2});
        pool.start();
        const auto loop = pool.loop(0);
        const auto peer = pool.loop(1);
        loop.submit(exercise(loop.worker(), peer.worker())).take_value().take_value();
        pool.join();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
