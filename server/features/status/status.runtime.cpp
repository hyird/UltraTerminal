#include "status.runtime.h"

#include <algorithm>
#include <utility>

namespace ultraterimal::server {
namespace {
constexpr std::size_t kMaxGlobalStatusSubscribers = 256;
} // namespace

StatusSubscription::StatusSubscription(ruvia::worker_ref worker, std::string user, bool adminScope, std::function<void()> onClose)
    : userId(std::move(user)),
      administration(adminScope),
      queue_(ruvia::make_channel<std::string>(std::move(worker), {.capacity_ = 64})),
      onClose_(std::move(onClose)) {}
StatusSubscription::~StatusSubscription() {
    close();
}
bool StatusSubscription::enqueue(std::string event) {
    if (closed_ || event.empty() || event.size() > 130) {
        return false;
    }
    if (pending_.contains(event)) {
        return true;
    }
    if (pending_.size() >= 64) {
        close();
        return false;
    }
    pending_.insert(event);
    if (!queue_.first.send(std::move(event)).accepted()) {
        close();
        return false;
    }
    return true;
}
bool StatusSubscription::hasPending(std::string_view event) const {
    return pending_.contains(event);
}
ruvia::task<std::optional<std::string>> StatusSubscription::receive(ruvia::stop_token stop) {
    auto result = co_await queue_.second.receive({.stop_token_ = std::move(stop)});
    if (!result.has_value() || closed_) {
        co_return std::nullopt;
    }
    auto event = std::move(result).take_value();
    pending_.erase(event);
    co_return event;
}
void StatusSubscription::setVisibleDevice(std::string_view deviceId, bool present) {
    if (present) {
        if (visibleDevices_.size() < 2048) {
            visibleDevices_.emplace(deviceId);
        }
    } else if (const auto it = visibleDevices_.find(deviceId); it != visibleDevices_.end()) {
        visibleDevices_.erase(it);
    }
}
bool StatusSubscription::hasVisibleDevice(std::string_view deviceId) const {
    return visibleDevices_.contains(deviceId);
}
void StatusSubscription::close() {
    const bool wasClosed = std::exchange(closed_, true);
    queue_.first.close();
    pending_.clear();
    if (!wasClosed && onClose_) {
        auto release = std::move(onClose_);
        release();
    }
}
std::shared_ptr<StatusSubscription> StatusHub::subscribe(ruvia::worker_ref worker, const std::string& user, bool administration, std::shared_ptr<std::atomic<std::size_t>> globalCount) {
    std::erase_if(subscribers_, [](const auto& weak) { const auto entry = weak.lock(); return !entry || entry->closed(); });
    if (subscribers_.size() >= 128 || std::count_if(subscribers_.begin(), subscribers_.end(), [&](const auto& weak) { const auto entry = weak.lock(); return entry && entry->userId == user; }) >= 4) {
        return {};
    }
    std::function<void()> release;
    if (globalCount) {
        auto current = globalCount->load(std::memory_order_relaxed);
        while (current < kMaxGlobalStatusSubscribers) {
            if (globalCount->compare_exchange_weak(current, current + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                break;
            }
        }
        if (current >= kMaxGlobalStatusSubscribers) {
            return {};
        }
        release = [counter = globalCount]() noexcept {
            counter->fetch_sub(1, std::memory_order_relaxed);
        };
    }
    std::shared_ptr<StatusSubscription> subscription;
    try {
        subscription = std::make_shared<StatusSubscription>(std::move(worker), user, administration, std::move(release));
        subscribers_.push_back(subscription);
    } catch (...) {
        if (!subscription && release) {
            release();
        }
        throw;
    }
    return subscription;
}
void StatusHub::publish(const std::string& event) {
    if (event.size() < 3 || event.size() > 260 || (event[0] != 'd' && event[0] != 'o' && event[0] != 'u' && event[0] != 'v') || event[1] != ':') {
        return;
    }
    const std::string_view target(event.data() + 2, event.size() - 2);
    for (const auto& weak : subscribers_) {
        const auto entry = weak.lock();
        if (!entry) {
            continue;
        }
        if (event[0] == 'd') {
            entry->enqueue(event);
        } else if (event[0] == 'o') {
            if (entry->hasVisibleDevice(target)) {
                entry->enqueue("d:" + std::string(target));
            }
        } else if (event[0] == 'v') {
            const auto split = target.find(':');
            if (split != std::string_view::npos && split > 0 && split + 1 < target.size()) {
                const auto deviceId = target.substr(0, split);
                const auto userId = target.substr(split + 1);
                if (entry->administration || entry->hasVisibleDevice(deviceId) || entry->userId == userId) {
                    entry->enqueue("d:" + std::string(deviceId));
                }
            }
        } else if (target == "*" || target == entry->userId) {
            entry->enqueue(event);
        }
    }
}
} // namespace ultraterimal::server
