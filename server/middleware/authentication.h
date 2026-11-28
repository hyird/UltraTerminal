#pragma once
#include <chrono>
#include <controller.h>
#include <task.h>

#include "config/server.runtime.h"
namespace ultraterimal::server {
inline ruvia::task<void> discardRejectedBody(ruvia::context& context) {
    try {
        co_await context.request().discard_body({.timeout_ = std::chrono::milliseconds(500)});
    } catch (...) {
        context.policy().header("Connection", "close");
    }
}
class BrowserOrigin final {
  public:
    ruvia::task<void> invoke(ruvia::context& context, ruvia::next& next) {
        if (context.request().header("Origin").value_or("") != context.worker_state<ServerRuntime>().config.origin) {
            co_await discardRejectedBody(context);
            context.respond(context.error({.status_ = ruvia::http_status::forbidden, .code_ = "origin_rejected", .message_ = "Origin rejected"}));
            co_return;
        }
        co_await next();
    }
};
class UserAuthentication final {
  public:
    ruvia::task<void> invoke(ruvia::context& context, ruvia::next& next) {
        const auto user = co_await context.worker_state<ServerRuntime>().identities.authenticate(context.db(), std::string(context.request().cookie("__Host-ultraterimal").value_or("")));
        if (!user) {
            co_await discardRejectedBody(context);
            context.respond(context.error({.status_ = ruvia::http_status::unauthorized, .code_ = "unauthorized", .message_ = "Authentication required"}));
            co_return;
        }
        const auto binding = context.bind_request_state(*user);
        co_await next();
    }
};
class ApiTokenAuthentication final {
  public:
    ruvia::task<void> invoke(ruvia::context& context, ruvia::next& next) {
        const auto header = context.request().header("Authorization").value_or("");
        constexpr std::string_view kBearer = "Bearer ";
        std::optional<AuthenticatedToken> auth;
        if (header.starts_with(kBearer)) {
            auth = co_await context.worker_state<ServerRuntime>().tokens.authenticate(context.db(), std::string(header.substr(kBearer.size())));
        }
        if (!auth) {
            co_await discardRejectedBody(context);
            context.respond(context.error({.status_ = ruvia::http_status::unauthorized, .code_ = "unauthorized", .message_ = "Valid API token required"}));
            co_return;
        }
        const auto binding = context.bind_request_state(*auth);
        co_await next();
    }
};
} // namespace ultraterimal::server
