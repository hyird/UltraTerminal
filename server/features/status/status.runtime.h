#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <ruvia/channel.h>
#include <ruvia/task.h>

namespace ultraterimal::server {
// Worker-owned invalidations. Only identifiers are queued; the writer rereads
// authorized state before delivery, so stale queued data cannot grant access.
class StatusSubscription {
  public:
    StatusSubscription(ruvia::worker_ref worker, std::string user, bool administration = false, std::function<void()> onClose = {});
    ~StatusSubscription();
    const std::string userId;
    const bool administration = false;
    bool enqueue(std::string event);
    bool hasPending(std::string_view event) const;
    ruvia::task<std::optional<std::string>> receive(ruvia::stop_token stop);
    void setVisibleDevice(std::string_view deviceId, bool present);
    bool hasVisibleDevice(std::string_view deviceId) const;
    void close();
    bool closed() const { return closed_; }

  private:
    std::pair<ruvia::channel_sender<std::string>, ruvia::channel_receiver<std::string>> queue_;
    std::set<std::string, std::less<>> pending_;
    std::set<std::string, std::less<>> visibleDevices_;
    std::function<void()> onClose_;
    bool closed_ = false;
};
class StatusHub {
  public:
    std::shared_ptr<StatusSubscription> subscribe(ruvia::worker_ref worker, const std::string& user, bool administration = false, std::shared_ptr<std::atomic<std::size_t>> globalCount = {});
    void publish(const std::string& event);

  private:
    std::vector<std::weak_ptr<StatusSubscription>> subscribers_;
};
} // namespace ultraterimal::server
