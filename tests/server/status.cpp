#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <ruvia/model_json.h>
#include <ruvia/worker_pool.h>

#include "features/status/device_view.types.h"
#include "features/status/status.runtime.h"

namespace {
using namespace ultraterimal::server;

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void snapshotPages() {
    require(ruvia::to_json(snapshotEvent({}, 0, {})) == R"({"type":"snapshot","devices":[],"page":0,"last":true})", "Empty fleet must complete the snapshot in one empty page");

    require(ruvia::to_json(deviceListResponse({}, {})) == R"({"devices":[]})", "Empty device listing must omit the cursor");
    IdPage<DeviceInfo> page;
    page.items.resize(kPageSize);
    for (std::size_t i = 0; i < page.items.size(); ++i) {
        auto& device = page.items[i];
        device.id = std::to_string(i);
        device.name = "Device " + device.id;
        device.ownerUsername = "owner";
        device.agentVersion = "1.1.0";
    }
    page.items.back().platform = "linux-x64";
    DeviceOnlineStates states;
    auto& live = states[page.items.front().id];
    live.online = true;
    live.platform = "linux-x64";
    live.agentVersion = "2.0.0";
    live.terminalAvailable = true;
    page.nextCursor = page.items.back().id;
    const auto response = deviceListResponse(page, states);
    require(response.get<"next_cursor">() && response.get<"next_cursor">()->view() == page.items.back().id && response.get<"devices">().size() == page.items.size(), "API device page lost its cursor or devices");
    const auto event = snapshotEvent(page, 1, states);
    require(event.get<"page">() == 1 && !event.get<"last">(), "Intermediate page prematurely completed the snapshot");
    const auto& devices = event.get<"devices">();
    require(devices.size() == page.items.size() && devices.front().get<"id">().view() == page.items.front().id && devices.back().get<"id">().view() == page.items.back().id, "Online lookup reordered or omitted devices");
    const auto& first = devices.front();
    require(first.get<"online">() && first.get<"terminal_available">() && first.get<"owner_username">().view() == "owner" && first.get<"platform">().view() == "linux-x64" && first.get<"agent_version">().value().view() == "2.0.0", "Online device did not use current capabilities and metadata");
    const auto& last = devices.back();
    require(!last.get<"online">() && !last.get<"terminal_available">() && last.get<"platform">().view() == "linux-x64" && last.get<"agent_version">().value().view() == "1.1.0" && last.is_null<"last_seen">(), "Offline device lost saved metadata or inherited live capabilities");
}

ruvia::task<void> invalidations(ruvia::worker_ref worker) {
    StatusBroadcastState broadcast;
    StatusHub hub(broadcast);
    auto user = hub.subscribe(worker, "alice", false);
    require(user != nullptr, "Status subscription refused");
    require(user->requestHeartbeat() && user->requestHeartbeat(), "A long-running snapshot was treated as an unanswered ping");

    // The database has not returned these devices yet. An online transition,
    // owner transfer or grant may race the very first page.
    hub.publish("o:hidden");
    for (int i = 0; i < 256; ++i) {
        hub.publish("o:later");
    }
    hub.publish("v:former:bob");
    hub.publish("o:granted");
    hub.publish("d:granted");
    hub.publish("o:acquired");
    hub.publish("v:acquired:alice");
    user->trackDevice("later");
    user->trackDevice("former");
    user->finishSnapshot();
    hub.publish("u:alice");
    hub.publish("u:*");
    require(user->requestHeartbeat(), "Repeated transitions exhausted the snapshot buffer");
    require(co_await user->receive({}) == "d:later", "Snapshot lost a transition or replayed an unrelated device");
    require(co_await user->receive({}) == "d:former", "Snapshot lost a transfer away from the viewer");
    require(user->forgetDevice("former") && !user->forgetDevice("former"), "A device removal must be emitted only once");
    require(co_await user->receive({}) == "d:granted", "A coalesced grant must override an online-only filter");
    hub.publish("o:granted");
    user->trackDevice("granted");
    require(co_await user->receive({}) == "d:acquired", "Owner transfer to the viewer was lost");
    require(co_await user->receive({}) == "u:*", "Account invalidation was lost");
    require(user->requestHeartbeat() && user->requestHeartbeat(), "A queued heartbeat interrupted a paged account refresh");
    require(co_await user->receive({}) == "h", "Repeated invalidations were not coalesced");
    hub.publish("o:former");
    hub.publish("r:hidden");
    hub.publish("c:unrelated:bob");
    hub.publish("v:other:bob");
    hub.publish("u:bob");
    require(user->requestHeartbeat(), "Next heartbeat refused");
    require(co_await user->receive({}) == "d:granted", "Transition during the grant lookup was lost");
    require(co_await user->receive({}) == "h", "Invisible devices leaked into live updates");
    hub.publish("d:never-seen");
    hub.publish("o:granted");
    hub.publish("r:granted");
    require(co_await user->receive({}) == "d:never-seen" && !user->forgetDevice("never-seen"), "An unsuccessful grant lookup disclosed a hidden ID in remove");
    require(co_await user->receive({}) == "d:granted" && user->forgetDevice("granted"), "Coalescing lost a revocation");
    user->close();

    auto large = hub.subscribe(worker, "alice", false);
    for (int i = 0; i < 4096; ++i) {
        large->trackDevice(std::to_string(i));
    }
    large->finishSnapshot();
    hub.publish("o:4095");
    require(large->requestHeartbeat(), "Large personal fleet closed its subscription");
    require(co_await large->receive({}) == "d:4095" && co_await large->receive({}) == "h", "Updates beyond the old personal fleet limit were dropped");
    hub.publish("o:4095");
    hub.publish("v:4095:bob");
    require(co_await large->receive({}) == "d:4095", "Uncached owner transfer was lost");
    require(!large->forgetDevice("4095") && large->closed(), "Ambiguous removal must resynchronize instead of disclosing a device ID");
    require(!(co_await large->receive({})), "An ambiguous removal left stale updates queued");

    std::vector<std::shared_ptr<StatusSubscription>> viewers;
    for (int i = 0; i < 300; ++i) {
        auto viewer = hub.subscribe(worker, "alice", false);
        require(viewer != nullptr, "Concurrent viewers hit a user, worker or global subscription quota");
        viewer->finishSnapshot();
        viewers.push_back(std::move(viewer));
    }
    hub.publish("c:created:bob");
    hub.publish("c:mine:alice");
    for (const auto& viewer : viewers) {
        require(co_await viewer->receive({}) == "d:mine", "New-device broadcast reached the wrong audience");
    }
    viewers.clear();
    require(broadcast.subscribers.load() == 0, "Viewer teardown leaked the broadcast fast-path count");

    auto admin = hub.subscribe(worker, "admin", true);
    require(admin != nullptr, "Administrator subscription refused");
    for (int i = 0; i < 4096; ++i) {
        admin->trackDevice(std::to_string(i));
    }
    admin->finishSnapshot();
    hub.publish("o:4095");
    hub.publish("v:4096:bob");
    require(admin->requestHeartbeat(), "Administrator stream closed on fleet growth");
    require(co_await admin->receive({}) == "d:4095" && co_await admin->receive({}) == "d:4096", "Administrator missed updates beyond the first page");
    require(co_await admin->receive({}) == "h", "Administrator heartbeat lost");
    hub.publish("r:never-delivered");
    require(co_await admin->receive({}) == "d:never-delivered" && !admin->forgetDevice("never-delivered"), "Administrator scope alone exposed a hidden ID via remove");

    auto building = hub.subscribe(worker, "alice", false);
    require(building != nullptr, "Second snapshot refused");
    broadcast.epoch.fetch_add(1);
    require(!admin->requestHeartbeat() && admin->closed(), "Idle subscription did not detect a dropped cross-worker publication");
    require(building->closed() && !(co_await building->receive({})), "Snapshot survived a publication gap");
    admin->close();
    building->close();
    auto resync = hub.subscribe(worker, "alice", false);
    require(resync && !resync->closed(), "Fresh snapshot inherited a previous publication gap");
    for (int i = 0; i < 1024 && !resync->closed(); ++i) {
        hub.publish("o:" + std::to_string(i));
    }
    require(resync->closed() && !(co_await resync->receive({})), "Snapshot overflow did not discard the incomplete stream");
    resync->close();
    auto recovered = hub.subscribe(worker, "alice", false);
    recovered->trackDevice("restored");
    recovered->finishSnapshot();
    hub.publish("o:restored");
    require(co_await recovered->receive({}) == "d:restored", "Overflow prevented a new stream from receiving updates");
    recovered->close();
    require(broadcast.subscribers.load() == 0, "Closing stale or overloaded streams leaked the broadcast count");
}
} // namespace

int main() {
    try {
        snapshotPages();
        ruvia::worker_pool pool({.loop_count_ = 1});
        pool.start();
        const auto loop = pool.loop(0);
        auto result = loop.submit(invalidations(loop.worker())).take_value();
        std::move(result).take_value();
        pool.join();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
