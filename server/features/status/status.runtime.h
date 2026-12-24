#pragma once
#include <atomic>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <ruvia/task.h>

#include "common/mailbox.h"

namespace ultraterimal::server {
struct StatusBroadcastState {
    std::atomic<std::size_t> subscribers{0};
    std::atomic<std::uint64_t> epoch{0};
};

// Worker-owned invalidations. Only identifiers are queued; the writer rereads
// authorized state before delivery, so stale queued data cannot grant access.
class StatusSubscription {
  public:
    StatusSubscription(ruvia::worker_ref worker, std::string user, bool administration, StatusBroadcastState& broadcast);
    ~StatusSubscription();
    const std::string userId;
    const bool administration;
    void trackDevice(std::string_view deviceId);
    [[nodiscard]] bool forgetDevice(std::string_view deviceId);
    void finishSnapshot() { snapshotting_ = false; }
    [[nodiscard]] bool requestHeartbeat();
    // Single writer; the view remains valid until the next receive.
    ruvia::task<std::optional<std::string_view>> receive(ruvia::stop_token stop);
    void close();
    bool closed() const { return closed_ || broadcast_.epoch.load(std::memory_order_acquire) != startEpoch_; }

  private:
    friend class StatusHub;
    struct Invalidation {
        bool recheck = false;
        bool mayRemove = false;
    };
    using Pending = std::map<std::string, Invalidation, std::less<>>;
    bool enqueue(const std::string& event, Invalidation change);
    bool possiblyVisible(std::string_view deviceId) const;

    StatusBroadcastState& broadcast_;
    const std::uint64_t startEpoch_;
    Pending pending_;
    Mailbox<Pending::iterator> queue_;
    std::set<std::string, std::less<>> visibleDevices_;
    // Bloom hits only request a fresh authorization check, never prove access.
    using VisibilityHints = std::bitset<65536>;
    std::unique_ptr<VisibilityHints> hints_;
    std::string inFlight_;
    bool mayRemove_ = false;
    bool snapshotting_ = true;
    bool closed_ = false;
};
class StatusHub {
  public:
    explicit StatusHub(StatusBroadcastState& broadcast) : broadcast_(broadcast) {}
    std::shared_ptr<StatusSubscription> subscribe(ruvia::worker_ref worker, const std::string& user, bool administration);
    void publish(const std::string& event);

  private:
    StatusBroadcastState& broadcast_;
    std::vector<std::weak_ptr<StatusSubscription>> subscribers_;
};
} // namespace ultraterimal::server
