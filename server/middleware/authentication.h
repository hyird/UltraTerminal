#pragma once
#include <chrono>

#include <ruvia/context.h>
#include <ruvia/db_installer.h>
#include <ruvia/middleware.h>
#include <ruvia/task.h>

#include "config/server.runtime.h"
namespace ultraterimal::server {
inline ruvia::task<void> discardRejectedBody(ruvia::context& context) {
    try {
        co_await context.discard_body({.timeout_ = std::chrono::milliseconds(500)});
    } catch (...) {
        context.response_overrides().header("Connection", "close");
    }
}
class BrowserOrigin final {
  public:
    ruvia::task<void> invoke(ruvia::context& context, ruvia::next& next) {
        const auto origin = context.request().unique_header("Origin");
        if (origin.status_ != ruvia::unique_lookup_status::found || origin.value_ != context.worker_state<ServerRuntime>().config.origin) {
            co_await discardRejectedBody(context);
            context.respond(context.error_response({.status_ = ruvia::http_status::forbidden, .code_ = "origin_rejected", .message_ = "Origin rejected"}));
            co_return;
        }
        co_await next();
    }
};
class UserAuthentication final {
  public:
    ruvia::task<void> invoke(ruvia::context& context, ruvia::next& next) {
        const auto cookie = context.request().unique_cookie("__Host-ultraterimal");
        std::optional<UserIdentity> user;
        if (cookie.status_ == ruvia::unique_lookup_status::found) {
            user = co_await context.worker_state<ServerRuntime>().identities.authenticate(ruvia::db(context), std::string(cookie.value_));
        }
        if (!user) {
            co_await discardRejectedBody(context);
            context.respond(context.error_response({.status_ = ruvia::http_status::unauthorized, .code_ = "unauthorized", .message_ = "Authentication required"}));
            co_return;
        }
        const auto binding = context.state().bind(*user);
        co_await next();
    }
};
class ApiTokenAuthentication final {
  public:
    ruvia::task<void> invoke(ruvia::context& context, ruvia::next& next) {
        const auto header = context.request().unique_header("Authorization");
        constexpr std::string_view kBearer = "Bearer ";
        std::optional<AuthenticatedToken> auth;
        if (header.status_ == ruvia::unique_lookup_status::found && header.value_.starts_with(kBearer)) {
            auth = co_await context.worker_state<ServerRuntime>().tokens.authenticate(ruvia::db(context), std::string(header.value_.substr(kBearer.size())));
        }
        if (!auth) {
            co_await discardRejectedBody(context);
            context.respond(context.error_response({.status_ = ruvia::http_status::unauthorized, .code_ = "unauthorized", .message_ = "Valid API token required"}));
            co_return;
        }
        const auto binding = context.state().bind(*auth);
        co_await next();
    }
};
} // namespace ultraterimal::server
