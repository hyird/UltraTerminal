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
void require(bool ok, const char* message) {
    if (!ok) {
        throw std::runtime_error(message);
    }
}
ruvia::task<void> exercise(ruvia::worker_ref worker, ruvia::worker_ref peer) {
    FileTransferHub hub;
    using Rejection = ultraterimal::wire::FileTransferRejected;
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
