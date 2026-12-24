#pragma once
#include <chrono>
#include <optional>

namespace ultraterimal::server {
// One acquisition only. The runtime serializes observations and renewals;
// never hold that lock across SQL, a timer wait, or a shutdown callback.
class GatewayLease {
  public:
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;
    static constexpr auto kDatabaseLifetime = std::chrono::seconds(10);
    static constexpr auto kLocalBudget = kDatabaseLifetime - std::chrono::seconds(3);
    static constexpr auto kRenewInterval = std::chrono::seconds(2);
    static constexpr auto kSqlTimeout = std::chrono::milliseconds(1500);
    static_assert(kRenewInterval + kSqlTimeout < kLocalBudget);

    explicit GatewayLease(Time dispatched) : deadline_(dispatched + kLocalBudget) {}

    [[nodiscard]] std::optional<Time> deadline(Time now) const noexcept {
        if (now >= deadline_) {
            return std::nullopt;
        }
        return deadline_;
    }

    // SQL can have taken effect as early as dispatch. Its reply must reach
    // us before the *previous* deadline even if the timer hasn't run yet.
    [[nodiscard]] bool confirm(Time dispatched, Time received, bool matched) noexcept {
        if (!matched || received >= deadline_) {
            revoke();
            return false;
        }
        deadline_ = dispatched + kLocalBudget;
        return true;
    }

    void revoke() noexcept { deadline_ = Time::min(); }

  private:
    Time deadline_;
};
} // namespace ultraterimal::server
