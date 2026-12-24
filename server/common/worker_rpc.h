#pragma once

#include <exception>
#include <memory>
#include <optional>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#include <ruvia/app.h>
#include <ruvia/web_worker.h>

#include "common/dispatch.types.h"
#include "common/mailbox.h"

namespace ultraterimal::server {
struct ServerRuntime;
inline ruvia::web_worker_ref resolveWebWorker(std::string_view key) {
    return ruvia::app().worker_for(key);
}

template <typename T>
struct WorkerRpcOutcome {
    std::optional<T> value;
    std::exception_ptr failure;
};

// A job accepted and then discarded during shutdown must wake its caller.
// The weak reply endpoint never keeps an abandoned request alive.
template <typename T>
class WorkerRpcGuard {
  public:
    explicit WorkerRpcGuard(const Mailbox<WorkerRpcOutcome<T>>& receiver) : reply_(receiver.reply()) {}
    WorkerRpcGuard(const WorkerRpcGuard&) = delete;
    WorkerRpcGuard& operator=(const WorkerRpcGuard&) = delete;
    WorkerRpcGuard(WorkerRpcGuard&& other) noexcept : reply_(std::exchange(other.reply_, std::nullopt)) {}
    WorkerRpcGuard& operator=(WorkerRpcGuard&&) = delete;
    ~WorkerRpcGuard() {
        if (reply_) {
            (void)reply_->complete({});
        }
    }
    bool answer(WorkerRpcOutcome<T> outcome) {
        auto reply = std::exchange(reply_, std::nullopt);
        return reply && reply->complete(std::move(outcome));
    }

  private:
    std::optional<typename Mailbox<WorkerRpcOutcome<T>>::Reply> reply_;
};

template <typename T>
auto workerReply(const ruvia::worker_ref& caller) {
    Mailbox<WorkerRpcOutcome<T>> receiver(caller);
    return std::pair{WorkerRpcGuard<T>(receiver), std::move(receiver)};
}

template <typename T, typename Fn>
DispatchResult<Mailbox<WorkerRpcOutcome<T>>> postWorkerCall(const ruvia::worker_ref& caller, const ruvia::web_worker_ref& target, Fn fn) {
    auto [reply, receiver] = workerReply<T>(caller);
    const auto posted = target.post([guard = std::move(reply), invoke = std::move(fn)](ruvia::web_worker_context& context) mutable -> ruvia::task<void> {
        WorkerRpcOutcome<T> result;
        try {
            auto& runtime = context.worker_state<ServerRuntime>();
            if constexpr (std::is_same_v<std::invoke_result_t<Fn&, ServerRuntime&>, ruvia::task<T>>) {
                result.value.emplace(co_await invoke(runtime));
            } else {
                result.value.emplace(invoke(runtime));
            }
        } catch (...) {
            result.failure = std::current_exception();
        }
        guard.answer(std::move(result));
        co_return;
    });
    if (!posted.accepted()) {
        return tl::unexpected(posted.status() == ruvia::post_status::queue_full ? DispatchError::kQueueFull : DispatchError::kStopping);
    }
    return std::move(receiver);
}

template <typename T>
ruvia::task<DispatchResult<T>> awaitWorkerCall(Mailbox<WorkerRpcOutcome<T>>& receiver, ruvia::operation_options options = {}) {
    auto result = co_await receiver.receive(std::move(options));
    if (!result.has_value()) {
        co_return tl::unexpected(DispatchError::kInterrupted);
    }
    auto outcome = std::move(result).take_value();
    if (outcome.failure) {
        std::rethrow_exception(outcome.failure);
    }
    if (!outcome.value) {
        co_return tl::unexpected(DispatchError::kInterrupted);
    }
    co_return std::move(*outcome.value);
}

template <typename T, typename Fn>
ruvia::task<DispatchResult<T>> callOnWebWorker(const ruvia::worker_ref& caller, ServerRuntime& local, ruvia::web_worker_ref target, Fn fn) {
    if (!target.valid()) {
        co_return tl::unexpected(DispatchError::kStopping);
    }
    if (target.is_current()) {
        if constexpr (std::is_same_v<std::invoke_result_t<Fn&, ServerRuntime&>, ruvia::task<T>>) {
            co_return co_await fn(local);
        } else {
            co_return fn(local);
        }
    }
    auto posted = postWorkerCall<T>(caller, target, std::move(fn));
    if (!posted) {
        co_return tl::unexpected(posted.error());
    }
    co_return co_await awaitWorkerCall(*posted);
}

template <typename Session, typename Endpoint, typename AttachFn, typename RollbackFn>
ruvia::task<std::optional<std::tuple<std::shared_ptr<Session>, std::shared_ptr<Endpoint>, bool>>>
attachSessionOnWebWorker(const ruvia::worker_ref& caller, ServerRuntime& local, ruvia::web_worker_ref target, AttachFn attachFn, RollbackFn rollbackFn) {
    if (!target.valid()) {
        co_return std::nullopt;
    }
    if (target.is_current()) {
        co_return attachFn(local, caller);
    }
    using Attached = std::tuple<std::shared_ptr<Session>, std::shared_ptr<Endpoint>, bool>;
    auto [reply, receiver] = workerReply<Attached>(caller);
    const auto posted = target.post([guard = std::move(reply), attach = std::move(attachFn), rollback = std::move(rollbackFn)](ruvia::web_worker_context& context) mutable -> ruvia::task<void> {
        WorkerRpcOutcome<Attached> out;
        std::shared_ptr<Session> created;
        try {
            auto attached = attach(context.worker_state<ServerRuntime>(), context.worker());
            if (std::get<2>(attached)) {
                created = std::get<0>(attached);
            }
            out.value.emplace(std::move(attached));
        } catch (...) {
            out.failure = std::current_exception();
        }
        if (!guard.answer(std::move(out)) && created) {
            rollback(context.worker_state<ServerRuntime>(), created);
        }
        co_return;
    });
    if (!posted.accepted()) {
        co_return std::nullopt;
    }
    // The attach is synchronous on the owner. Request cancellation must not
    // abandon a created session between accepted handoff and caller cleanup.
    auto result = co_await awaitWorkerCall(receiver);
    if (!result) {
        co_return std::nullopt;
    }
    co_return std::move(*result);
}
} // namespace ultraterimal::server
