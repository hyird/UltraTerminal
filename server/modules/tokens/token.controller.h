#pragma once
#include <ruvia/controller.h>
#include <ruvia/middleware.h>
#include <ruvia/model_binding.h>
#include <ruvia/rate_limiting.h>
#include <ruvia/task.h>

#include "middleware/authentication.h"
#include "middleware/csrf.h"
#include "modules/tokens/token.types.h"

namespace ultraterimal::server {
class TokenController final {
  public:
    RUVIA_CONTROLLER_GROUP("/api", BrowserCsrf)
    RUVIA_ROUTES_BEGIN(TokenController)
    RUVIA_GET("/tokens", list, UserAuthentication, ruvia::strict_query_model<IdPageQuery>);
    RUVIA_POST("/tokens/create", create, BrowserOrigin, UserAuthentication, ruvia::rate_limit<20, 60000>, ruvia::strict_json_body<CreateTokenRequest>);
    RUVIA_POST("/tokens/revoke", revoke, BrowserOrigin, UserAuthentication, ruvia::rate_limit<30, 60000>, ruvia::strict_json_body<RevokeTokenRequest>);
    RUVIA_ROUTES_END

  private:
    ruvia::task<ruvia::http_response> list(ruvia::context& context, const IdPageQuery& query);
    ruvia::task<ruvia::http_response> create(ruvia::context& context, const CreateTokenRequest& body);
    ruvia::task<ruvia::http_response> revoke(ruvia::context& context, const RevokeTokenRequest& body);
};
} // namespace ultraterimal::server
