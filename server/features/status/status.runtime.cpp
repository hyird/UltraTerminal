#include "status.runtime.h"

#include <algorithm>
#include <utility>

#include "common/page.types.h"

namespace ultraterimal::server {
namespace {
constexpr std::size_t kMaxPending = 64;
constexpr std::size_t kMaxIdentifierBytes = 128;

auto hintBits(std::string_view id) {
    const auto hash = std::hash<std::string_view>{}(id);
    return std::pair{static_cast<std::uint16_t>(hash), static_cast<std::uint16_t>(hash >> 16)};
}
} // namespace

StatusSubscription::StatusSubscription(ruvia::worker_ref worker, std::string user, bool adminScope, StatusBroadcastState& broadcast)
    : userId(std::move(user)),
      administration(adminScope),
      broadcast_(broadcast),
      startEpoch_(broadcast.epoch.load(std::memory_order_acquire)),
      queue_(std::move(worker), kMaxPending) {
    broadcast_.subscribers.fetch_add(1, std::memory_order_release);
}
StatusSubscription::~StatusSubscription() {
    close();
}
bool StatusSubscription::enqueue(const std::string& event, Invalidation change) {
    if (closed()) {
        return false;
    }
    // Defer filtering while a snapshot or grant lookup could still make this
    // device visible. The writer checks the database before every upsert.
    if (!change.recheck && !snapshotting_ && inFlight_ != event && !possiblyVisible(std::string_view(event).substr(2))) {
        return true;
    }
    const auto [it, inserted] = pending_.try_emplace(event, change);
    if (!inserted) {
        it->second.recheck |= change.recheck;
        it->second.mayRemove |= change.mayRemove;
        return true;
    }
    // Map iterators survive insertions, so the bounded queue needs no ID copy.
    if (!queue_.push(it)) {
        close();
        return false;
    }
    return true;
}
bool StatusSubscription::requestHeartbeat() {
    // The initial snapshots and later account refreshes keep the client alive
    // page by page. A queued ping cannot run until their final page.
    if (snapshotting_ || inFlight_.starts_with("u:")) {
        return !closed();
    }
    return !pending_.contains("h") && enqueue("h", {.recheck = true});
}
ruvia::task<std::optional<std::string_view>> StatusSubscription::receive(ruvia::stop_token stop) {
    inFlight_.clear();
    while (!closed()) {
        auto result = co_await queue_.receive({.stop_token_ = stop});
        if (!result.has_value() || closed()) {
            break;
        }
        auto pending = pending_.extract(std::move(result).take_value());
        if (!pending.mapped().recheck && !possiblyVisible(std::string_view(pending.key()).substr(2))) {
            continue;
        }
        mayRemove_ = pending.mapped().mayRemove;
        inFlight_ = std::move(pending.key());
        co_return std::string_view(inFlight_);
    }
    co_return std::nullopt;
}
bool StatusSubscription::possiblyVisible(std::string_view deviceId) const {
    if (visibleDevices_.contains(deviceId)) {
        return true;
    }
    if (!hints_) {
        return false;
    }
    const auto [a, b] = hintBits(deviceId);
    return hints_->test(a) && hints_->test(b);
}
void StatusSubscription::trackDevice(std::string_view deviceId) {
    // Keep exact evidence for one page. Larger fleets use constant-space
    // routing hints for the remaining IDs, with no admission or delivery cap.
    if (visibleDevices_.size() < kPageSize) {
        visibleDevices_.emplace(deviceId);
    } else if (!visibleDevices_.contains(deviceId)) {
        if (!hints_) {
            hints_ = std::make_unique<VisibilityHints>();
        }
        const auto [a, b] = hintBits(deviceId);
        hints_->set(a).set(b);
    }
}
bool StatusSubscription::forgetDevice(std::string_view deviceId) {
    if (!mayRemove_) {
        return false;
    }
    const auto found = visibleDevices_.find(deviceId);
    if (found != visibleDevices_.end()) {
        visibleDevices_.erase(found);
        return true;
    }
    if (possiblyVisible(deviceId)) {
        // A missing row may mean either revoked access or a false positive.
        // Rebuild rather than ever disclose an unconfirmed ID in a remove.
        close();
    }
    return false;
}
void StatusSubscription::close() {
    if (std::exchange(closed_, true)) {
        return;
    }
    queue_.discard();
    pending_.clear();
    visibleDevices_.clear();
    hints_.reset();
    broadcast_.subscribers.fetch_sub(1, std::memory_order_relaxed);
}
std::shared_ptr<StatusSubscription> StatusHub::subscribe(ruvia::worker_ref worker, const std::string& user, bool administration) {
    if (subscribers_.size() == subscribers_.capacity()) {
        std::erase_if(subscribers_, [](const auto& weak) { const auto entry = weak.lock(); return !entry || entry->closed(); });
    }
    auto subscription = std::make_shared<StatusSubscription>(std::move(worker), user, administration, broadcast_);
    subscribers_.push_back(subscription);
    return subscription;
}
void StatusHub::publish(const std::string& event) {
    if (subscribers_.empty() || event.size() < 3 || event[1] != ':') {
        return;
    }
    const auto kind = event.front();
    auto target = std::string_view(event).substr(2);
    std::string_view newOwner;
    if (kind == 'v' || kind == 'c') {
        const auto split = target.find(':');
        if (split == std::string_view::npos || split == 0 || split + 1 == target.size()) {
            return;
        }
        newOwner = target.substr(split + 1);
        target = target.substr(0, split);
    } else if (kind != 'd' && kind != 'o' && kind != 'r' && kind != 'u') {
        return;
    }
    if (target.size() > kMaxIdentifierBytes || newOwner.size() > kMaxIdentifierBytes) {
        return;
    }
    std::string key = kind == 'u' ? "u:*" : "d:";
    if (kind != 'u') {
        key.append(target);
    }
    std::erase_if(subscribers_, [&](const auto& weak) {
        const auto entry = weak.lock();
        if (!entry || entry->closed()) {
            return true;
        }
        if (kind == 'u') {
            if (target == "*" || target == entry->userId) {
                entry->enqueue(key, {.recheck = true});
            }
        } else if (kind != 'c' || entry->administration || newOwner == entry->userId) {
            entry->enqueue(key, {.recheck = entry->administration || kind == 'd' || newOwner == entry->userId, .mayRemove = kind == 'r' || kind == 'v'});
        }
        return entry->closed();
    });
}
} // namespace ultraterimal::server
