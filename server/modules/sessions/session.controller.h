#pragma once
#include <ruvia/controller.h>
#include <ruvia/middleware.h>
#include <ruvia/model_binding.h>
#include <ruvia/rate_limiting.h>
#include <ruvia/task.h>

#include "common/http.h"
#include "middleware/authentication.h"
#include "middleware/csrf.h"
#include "session.schema.h"
#include "session.types.h"

namespace ultraterimal::server {
class SessionController final {
  public:
    RUVIA_CONTROLLER_GROUP("/api/sessions", BrowserCsrf)
    RUVIA_ROUTES_BEGIN(SessionController)
    RUVIA_POST("", create, BrowserOrigin, UserAuthentication, ruvia::rate_limit<30, 60000>, ruvia::strict_json_body<SessionCreateRequest>);
    RUVIA_GET("/:id", get, UserAuthentication);
    RUVIA_POST("/:id/close", close, BrowserOrigin, UserAuthentication, ruvia::strict_json_body<EmptyRequest>);
    RUVIA_ROUTES_END

  private:
    ruvia::task<ruvia::http_response> create(ruvia::context& context, const SessionCreateRequest& body);
    ruvia::task<ruvia::http_response> get(ruvia::context& context);
    ruvia::task<ruvia::http_response> close(ruvia::context& context);
};
} // namespace ultraterimal::server
