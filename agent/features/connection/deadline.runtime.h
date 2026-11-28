#pragma once

#include <asio/any_io_executor.hpp>
#include <asio/steady_timer.hpp>
#include <chrono>
#include <cstdint>
#include <memory>
#include <system_error>
#include <utility>

namespace ultraterimal::agent {

// Generation-guarded deadline timer so cancelled or disarmed callbacks can never
// fire on a subsequent operation or reference a destroyed caller.
class ScopedDeadline {
  public:
    explicit ScopedDeadline(asio::any_io_executor executor)
        : timer_(std::move(executor)), generation_(std::make_shared<std::uint64_t>(0)) {}

    ScopedDeadline(const ScopedDeadline&) = delete;
    ScopedDeadline& operator=(const ScopedDeadline&) = delete;

    ~ScopedDeadline() { disarm(); }

    template <typename Duration, typename Callback>
    void arm(Duration duration, Callback&& onTimeout) {
        const auto gen = ++(*generation_);
        timer_.expires_after(duration);
        timer_.async_wait([guard = generation_, gen, fn = std::forward<Callback>(onTimeout)](std::error_code error) mutable {
            if (!error && *guard == gen) {
                fn();
            }
        });
    }

    void disarm() noexcept {
        if (generation_) {
            ++(*generation_);
        }
        try {
            timer_.cancel();
        } catch (...) {
            // Best-effort cancellation on teardown.
        }
    }

  private:
    asio::steady_timer timer_;
    std::shared_ptr<std::uint64_t> generation_;
};

} // namespace ultraterimal::agent
