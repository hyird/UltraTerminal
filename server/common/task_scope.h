#pragma once

#include <exception>

#include <ruvia/task.h>
#include <ruvia/task_scope.h>
#include <ruvia/worker_ref.h>

namespace ultraterimal::server {
template <typename Body, typename OnError>
ruvia::task<void> runTaskScope(const ruvia::worker_ref& worker, Body body, OnError onError) {
    ruvia::task_scope scope(worker);
    std::exception_ptr bodyFailure;
    try {
        co_await body(scope);
    } catch (...) {
        bodyFailure = std::current_exception();
        onError();
    }
    scope.request_stop();
    try {
        co_await scope.join();
    } catch (...) {
        if (!bodyFailure) {
            onError();
            throw;
        }
    }
    if (bodyFailure) {
        std::rethrow_exception(bodyFailure);
    }
}
} // namespace ultraterimal::server
