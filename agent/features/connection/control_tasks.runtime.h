#pragma once
#include <asio/bind_executor.hpp>
#include <asio/co_spawn.hpp>
#include <concepts>
#include <cstddef>
#include <exception>
#include <functional>
#include <string_view>
#include <utility>

#include <ruvia/asio_bridge.h>
#include <ruvia/blocking_pool.h>
#include <ruvia/stop_token.h>
#include <ruvia/worker_pool.h>
#include <ruvia/worker_signal.h>

namespace ultraterimal::agent {
// Admission depends on the resource used, not the wire message type.
enum class ControlTask { kAsync,
                         kBlocking,
                         kExec };

// One scope per authenticated connection. Admission, completion and joining all
// run on its owner, even when the child runs on a different worker.
class ControlTasks {
  public:
    ControlTasks(ruvia::event_loop_ref owner, ruvia::worker_pool* pool, std::function<void()> disconnect)
        : owner_(std::move(owner)), pool_(pool), disconnect_(std::move(disconnect)), drained_(owner_.worker()) {}
    ControlTasks(const ControlTasks&) = delete;
    ControlTasks& operator=(const ControlTasks&) = delete;

    const ruvia::event_loop_ref& owner() const { return owner_; }
    ruvia::event_loop_ref nextLoop() const { return pool_ ? pool_->next_loop() : owner_; }
    ruvia::event_loop_ref sessionLoop(std::string_view id) const { return pool_ ? pool_->loop_for(id) : owner_; }
    ruvia::worker_pool* pool() const { return pool_; }
    ruvia::stop_token token() const { return stop_.token(); }
    void cancel() { stop_.request_stop(); }
    bool available(ControlTask kind) const {
        if (stop_.stop_requested() || !owner_.worker().accepting()) {
            return false;
        }
        const auto* blocking = owner_.worker().blocking_pool();
        if (kind == ControlTask::kAsync || !blocking) {
            return true;
        }
        // A long-running command must not own the last thread needed to read
        // credentials, run maintenance or deliver the command's own reply.
        if (kind == ControlTask::kExec && commands_ >= (blocking->thread_count() > 1 ? blocking->thread_count() - 1 : 1)) {
            return false;
        }
        return blocking->stats().queued_ < blocking->queue_capacity();
    }

    // The factory runs synchronously, and only on admission. The child must own
    // its arguments. Completion also performs cleanup on cancellation.
    template <typename Factory, typename Done>
    [[nodiscard]] bool spawn(ControlTask kind, ruvia::event_loop_ref target, Factory&& factory, Done done) {
        if (!available(kind)) {
            return false;
        }
        const auto status = target.worker().post_factory([&]() -> ruvia::move_only_function<void()> {
            auto work = std::forward<Factory>(factory)();
            return [this, target, work = std::move(work), done = std::move(done), launch = Launch(*this, kind)]() mutable {
                auto complete = [this, launch = std::move(launch), done = std::move(done)](std::exception_ptr failure, auto... result) mutable
                    requires std::invocable<Done&, std::exception_ptr, decltype(result)...>
                {
                    try {
                        done(std::move(failure), std::move(result)...);
                    } catch (...) {
                        disconnect_();
                    }
                    launch.finish();
                };
                asio::co_spawn(ruvia::asio_executor(target), std::move(work), asio::bind_executor(ruvia::asio_executor(owner_), std::move(complete)));
            };
        });
        return status == ruvia::post_status::accepted;
    }

    ruvia::task<void> join() {
        while (count_ != 0) {
            co_await drained_.wait();
        }
    }

  private:
    // A worker may abandon an accepted post during failure. Its last owner
    // must wake the connection's join even if co_spawn was never entered.
    struct Launch {
        ControlTasks* tasks;
        ControlTask kind;

        Launch(ControlTasks& scope, ControlTask type) : tasks(&scope), kind(type) {
            ++scope.count_;
            scope.commands_ += kind == ControlTask::kExec;
        }
        Launch(Launch&& other) noexcept : tasks(std::exchange(other.tasks, nullptr)), kind(other.kind) {}
        ~Launch() {
            if (tasks && !tasks->owner_.worker().defer_completion([owner = tasks, type = kind] {
                    owner->disconnect_();
                    owner->release(type);
                })) {
                std::terminate();
            }
        }
        void finish() {
            std::exchange(tasks, nullptr)->release(kind);
        }
    };

    void release(ControlTask kind) {
        commands_ -= kind == ControlTask::kExec;
        if (--count_ == 0) {
            drained_.notify();
        }
    }

    ruvia::event_loop_ref owner_;
    ruvia::worker_pool* pool_;
    std::function<void()> disconnect_;
    ruvia::worker_signal drained_;
    ruvia::stop_source stop_;
    std::size_t commands_ = 0;
    std::size_t count_ = 0;
};
} // namespace ultraterimal::agent
