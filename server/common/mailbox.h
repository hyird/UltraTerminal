#pragma once

#include <coroutine>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

#include <ruvia/operation_options.h>
#include <ruvia/task.h>
#include <ruvia/worker_timer.h>
#include <ruvia/worker_wait.h>

namespace ultraterimal::server {
namespace detail {
// A single suspended reader or writer. The caller checks the condition under
// the same lock that publishes the waiter. Only the winner detaches the node;
// the continuation always runs on the waiting Worker, never on the producer.
class MailboxWait final : private ruvia::worker_completion_node {
  public:
    MailboxWait(std::unique_lock<std::mutex>& lock, MailboxWait*& slot, const ruvia::worker_ref& worker, ruvia::operation_options options)
        : worker_completion_node{nullptr, resume}, lock_(lock), mutex_(*lock.mutex()), slot_(slot), worker_(worker), bounds_(std::move(options)) {}
    MailboxWait(const MailboxWait&) = delete;
    MailboxWait& operator=(const MailboxWait&) = delete;

    bool await_ready() {
        if (slot_) {
            throw std::logic_error("Concurrent waits on a mailbox endpoint");
        }
        bounds_.start(worker_, "Mailbox wait outside its Worker");
        if (const auto ended = bounds_.ended()) {
            status_ = *ended;
            return true;
        }
        return false;
    }
    bool await_suspend(std::coroutine_handle<> continuation) {
        if (!bounds_.arm_deadline<MailboxWait, &MailboxWait::interrupt>(*this)) {
            status_ = ruvia::wait_status::worker_stopping;
            return false;
        }
        continuation_ = continuation;
        slot_ = this;
        lock_.unlock();
        if (bounds_.token().stoppable()) {
            bounds_.token().register_callback(stop_, [this]() noexcept { interrupt(ruvia::wait_status::cancelled); });
        }
        return true;
    }
    ruvia::wait_status await_resume() {
        stop_.reset();
        bounds_.cancel_deadline();
        if (!lock_.owns_lock()) {
            lock_.lock();
        }
        return status_;
    }
    static void wake(MailboxWait*& slot, ruvia::wait_status status = ruvia::wait_status::value) noexcept {
        if (auto* wait = std::exchange(slot, nullptr)) {
            wait->status_ = status;
            wait->worker_.enqueue_completion_or_terminate(*wait);
        }
    }

  private:
    void interrupt(ruvia::wait_status status) noexcept {
        std::lock_guard lock(mutex_);
        if (slot_ == this) {
            wake(slot_, status);
        }
    }
    static void resume(ruvia::worker_completion_node* node) noexcept { static_cast<MailboxWait*>(node)->continuation_.resume(); }
    std::unique_lock<std::mutex>& lock_;
    std::mutex& mutex_;
    MailboxWait*& slot_;
    const ruvia::worker_ref& worker_;
    ruvia::wait_bounds bounds_;
    std::coroutine_handle<> continuation_;
    ruvia::wait_status status_ = ruvia::wait_status::value;
    ruvia::stop_registration stop_;
};
} // namespace detail

enum class MailboxTimeout { kKeepOpen,
                            kCloseIfEmpty };

// One reader on its owning Worker; nonblocking producers from any thread.
// A stream may also have one backpressured writer. Close drains accepted
// records (including the peer's final status); discard aborts the stream.
template <typename T>
class Mailbox final {
    using Wait = detail::MailboxWait;
    struct State {
        ruvia::worker_shutdown_registration shutdown_registration_, writerShutdown;
        ruvia::worker_ref reader, writer;
        std::mutex mutex;
        Wait* readable = nullptr;
        Wait* writable = nullptr;
        std::optional<T> first;
        std::vector<std::optional<T>> remaining;
        std::size_t head = 0, count = 0;
        bool closed = false;

        State(ruvia::worker_ref worker, std::size_t capacity) : reader(std::move(worker)), remaining(capacity - 1) {}
        const ruvia::worker_ref& worker() const noexcept { return reader; }
        void worker_stopping() noexcept {
            std::lock_guard lock(mutex);
            closeLocked(ruvia::wait_status::worker_stopping);
        }
        void closeLocked(ruvia::wait_status status) noexcept {
            closed = true;
            Wait::wake(readable, status);
            Wait::wake(writable, status);
        }
        std::size_t capacity() const noexcept { return remaining.size() + 1; }
        std::optional<T>& at(std::size_t index) { return index == 0 ? first : remaining[index - 1]; }
        bool pushLocked(T&& value) {
            if (closed || count == capacity()) {
                return false;
            }
            at((head + count) % capacity()).emplace(std::move(value));
            ++count;
            Wait::wake(readable);
            return true;
        }
    };

  public:
    explicit Mailbox(ruvia::worker_ref worker, std::size_t capacity = 1) {
        if (!capacity) {
            throw std::invalid_argument("Mailbox capacity must be positive");
        }
        state_ = ruvia::make_worker_wait_state<State>(std::move(worker), capacity);
    }
    Mailbox(const Mailbox&) = delete;
    Mailbox& operator=(const Mailbox&) = delete;
    Mailbox(Mailbox&&) noexcept = default;
    Mailbox& operator=(Mailbox&&) = delete;
    ~Mailbox() {
        if (state_) {
            close();
        }
    }

    // Non-owning, one-use reply capability. A timed-out caller cannot keep
    // a late payload alive. Acceptance and receiver retirement serialize here.
    class Reply {
      public:
        explicit Reply(const std::shared_ptr<State>& state) : state_(state) {}
        bool complete(T value) const {
            auto state = state_.lock();
            if (!state) {
                return false;
            }
            std::lock_guard lock(state->mutex);
            if (!state->pushLocked(std::move(value))) {
                return false;
            }
            state->closeLocked(ruvia::wait_status::closed);
            return true;
        }

      private:
        std::weak_ptr<State> state_;
    };
    Reply reply() const { return Reply(state_); }
    [[nodiscard]] bool push(T&& value) {
        std::lock_guard lock(state_->mutex);
        return state_->pushLocked(std::move(value));
    }
    [[nodiscard]] bool push(const T& value) {
        std::lock_guard lock(state_->mutex);
        return !state_->closed && state_->count < state_->capacity() && state_->pushLocked(T(value));
    }
    ruvia::task<ruvia::wait_result<T>> receive(ruvia::operation_options options = {}, MailboxTimeout onTimeout = MailboxTimeout::kKeepOpen) {
        using Result = ruvia::wait_result<T>;
        auto& state = *state_;
        if (!state.reader.is_current()) {
            throw std::logic_error("Mailbox read outside its Worker");
        }
        if (options.stop_token_.stop_requested()) {
            co_return Result::from_status(ruvia::wait_status::cancelled);
        }
        std::unique_lock lock(state.mutex);
        if (!state.count && !state.closed) {
            const auto status = co_await Wait(lock, state.readable, state.reader, std::move(options));
            if (status == ruvia::wait_status::timed_out && onTimeout == MailboxTimeout::kCloseIfEmpty) {
                // A producer may have won the lock between timer wake and resume.
                // Keep an accepted reply (and its stream), or atomically retire
                // the empty endpoint before allowing a replacement.
                if (!state.count && !state.closed) {
                    state.closeLocked(ruvia::wait_status::closed);
                    co_return Result::from_status(status);
                }
            } else if (status != ruvia::wait_status::value) {
                co_return Result::from_status(status);
            }
        }
        if (!state.count) {
            co_return Result::from_status(ruvia::wait_status::closed);
        }
        auto& slot = state.at(state.head);
        auto result = Result::from_value(std::move(*slot));
        slot.reset();
        state.head = (state.head + 1) % state.capacity();
        --state.count;
        Wait::wake(state.writable);
        co_return result;
    }
    ruvia::task<bool> send(T value, ruvia::operation_options options = {}) {
        if (options.stop_token_.stop_requested()) {
            co_return false;
        }
        auto& state = *state_;
        std::unique_lock lock(state.mutex);
        if (!state.closed && state.count == state.capacity()) {
            if (!state.writer.valid()) {
                state.writer = ruvia::worker_ref::current();
                if (!state.writer.register_shutdown(state_, &State::writerShutdown)) {
                    state.closeLocked(ruvia::wait_status::worker_stopping);
                    co_return false;
                }
            }
            const auto status = co_await Wait(lock, state.writable, state.writer, std::move(options));
            if (status != ruvia::wait_status::value) {
                co_return false;
            }
        }
        co_return state.pushLocked(std::move(value));
    }
    void close() noexcept {
        std::lock_guard lock(state_->mutex);
        state_->closeLocked(ruvia::wait_status::closed);
    }
    void discard() noexcept {
        std::lock_guard lock(state_->mutex);
        state_->closeLocked(ruvia::wait_status::closed);
        state_->first.reset();
        state_->remaining.clear();
        state_->count = 0;
    }

  private:
    std::shared_ptr<State> state_;
};
} // namespace ultraterimal::server
