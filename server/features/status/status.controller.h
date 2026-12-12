#pragma once
#include <ruvia/controller.h>
#include <ruvia/task.h>

#include "middleware/authentication.h"
namespace ultraterimal::server {
class StatusController final {
  public:
    RUVIA_CONTROLLER_GROUP("/api")
    RUVIA_ROUTES_BEGIN(StatusController)
    RUVIA_GET_WS("/events", events, BrowserOrigin, UserAuthentication);
    RUVIA_ROUTES_END
  private:
    ruvia::task<void> events(ruvia::upgraded_context& context, ruvia::websocket& socket);
};
} // namespace ultraterimal::server
