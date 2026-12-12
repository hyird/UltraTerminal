#pragma once
#include <chrono>
#include <exception>
#include <stdexcept>
#include <utility>

#include <ruvia/failure_report.h>
#include <ruvia/worker_ref.h>
#include <ruvia/worker_timer.h>

namespace ultraterimal::agent {
// Arm and replace deadlines on the worker that owns the operation.
class ScopedDeadline {
  public:
    template <typename Callback>
    void arm(std::chrono::steady_clock::duration timeout, Callback&& onTimeout) {
        armAt(std::chrono::steady_clock::now() + timeout, std::forward<Callback>(onTimeout));
    }

    template <typename Callback>
    void armAt(std::chrono::steady_clock::time_point deadline, Callback&& onTimeout) {
        timer_.cancel();
        if (!timer_.schedule(ruvia::worker_ref::current(), deadline, [callback = std::forward<Callback>(onTimeout)](ruvia::worker_timer_status status) mutable noexcept {
                if (status == ruvia::worker_timer_status::expired) {
                    try {
                        callback();
                    } catch (...) {
                        ruvia::report_unhandled_failure("Agent deadline", std::current_exception());
                    }
                }
            })) {
            throw std::runtime_error("Agent worker stopping");
        }
    }

    void disarm() noexcept { timer_.cancel(); }

  private:
    ruvia::worker_timer_registration timer_;
};
} // namespace ultraterimal::agent
