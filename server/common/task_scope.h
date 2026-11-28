#pragma once

#include <exception>
#include <task.h>
#include <task_scope.h>
#include <utility>

namespace ultraterimal::server {
template <typename Worker, typename Body, typename OnError>
ruvia::task<void> runTaskScope(Worker worker, Body body, OnError onError) {
    ruvia::task_scope scope(worker);
    bool scopeJoined = false;
    std::exception_ptr scopeFailure;
    try {
        co_await body(scope);
        scope.request_stop();
        scopeJoined = true;
        co_await scope.join();
    } catch (...) {
        scopeFailure = std::current_exception();
        onError();
    }
    if (!scopeJoined) {
        scope.request_stop();
        try {
            co_await scope.join();
        } catch (...) {
            if (!scopeFailure) {
                scopeFailure = std::current_exception();
            }
        }
    }
    if (scopeFailure) {
        std::rethrow_exception(scopeFailure);
    }
}
} // namespace ultraterimal::server
