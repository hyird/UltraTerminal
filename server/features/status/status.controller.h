#pragma once
#include <string_view>

#include <ruvia/controller.h>
#include <ruvia/http_protocol.h>
#include <ruvia/task.h>

#include "middleware/authentication.h"
namespace ultraterimal::server {
class StatusController final {
  public:
    RUVIA_CONTROLLER_GROUP("/api")
    RUVIA_ROUTES_BEGIN(StatusController)
    RUVIA_GET_WS("/events", events, {.max_message_bytes_ = ruvia::protocol_byte_limit::limited(kPong.size())}, BrowserOrigin, UserAuthentication);
    RUVIA_ROUTES_END
  private:
    static constexpr std::string_view kPong = R"({"type":"pong"})";
    ruvia::task<void> events(ruvia::upgraded_context& context, ruvia::websocket& socket);
};
} // namespace ultraterimal::server
