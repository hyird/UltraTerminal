#include "common/http.h"

#include <array>
#include <iostream>
#include <stdexcept>
#include <string>

#include <ruvia/app.h>
#include <ruvia/controller.h>
#include <ruvia/http_cookie.h>
#include <ruvia/model_binding.h>
#include <ruvia/security_middleware.h>
#include <ruvia/test_app.h>

#include "middleware/csrf.h"
#include "modules/identity/identity.types.h"

namespace {
RUVIA_MODEL(CreatedResponse, RUVIA_REQUIRED_FIELD(created, bool));
RUVIA_MODEL(DiscardedResponse, RUVIA_REQUIRED_FIELD(discarded, bool));
RUVIA_MODEL(EchoRequest,
            RUVIA_REQUIRED_FIELD(name, ruvia::model_string, RUVIA_NOT_EMPTY("name required"), RUVIA_MAX_BYTES(16, "name too long"), RUVIA_CUSTOM(ultraterimal::server::noNul, "invalid character")));
RUVIA_MODEL(EchoResponse, RUVIA_REQUIRED_FIELD(name, ruvia::model_string));
RUVIA_MODEL(LookupQuery,
            RUVIA_REQUIRED_FIELD(id, ruvia::model_string, RUVIA_NOT_EMPTY("id required"), RUVIA_MAX_BYTES(16, "id too long"), RUVIA_CUSTOM(ultraterimal::server::noNul, "invalid character")));
class ResponseController final {
  public:
    RUVIA_CONTROLLER_GROUP("/response-contract", ultraterimal::server::BrowserCsrf)
    RUVIA_ROUTES_BEGIN(ResponseController)
    RUVIA_GET("/created", created);
    RUVIA_GET("/replaced", replaced);
    RUVIA_GET("/lookup", lookup, ruvia::query_model<LookupQuery>);
    RUVIA_GET("/page", page, ruvia::strict_query_model<ultraterimal::server::IdPageQuery>);
    RUVIA_POST("/echo", echo, ruvia::strict_json_body<EchoRequest>);
    RUVIA_ROUTES_END

  private:
    ruvia::task<ruvia::http_response> created(ruvia::context& context) {
        const std::array<ruvia::set_cookie_options, 1> cookies{{{.name_ = "contract", .value_ = "value", .attributes_ = {.path_ = "/", .same_site_ = ruvia::cookie_same_site::strict, .http_only_ = ruvia::cookie_attribute_policy::emit, .secure_ = ruvia::cookie_attribute_policy::emit}}}};
        CreatedResponse response;
        response.set<"created">(true);
        co_return ultraterimal::server::jsonResponse(context, response, {.status_ = ruvia::http_status::created, .cookies_ = cookies});
    }
    ruvia::task<ruvia::http_response> replaced(ruvia::context& context) {
        DiscardedResponse response;
        response.set<"discarded">(true);
        auto discarded = ultraterimal::server::jsonResponse(context, response);
        (void)discarded;
        co_return context.error_response({.status_ = ruvia::http_status::forbidden, .code_ = "denied", .message_ = "Denied"});
    }
    ruvia::task<ruvia::http_response> lookup(ruvia::context& context, const LookupQuery& query) {
        EchoResponse response;
        response.set<"name">(query.get<"id">().view());
        co_return ultraterimal::server::jsonResponse(context, response);
    }
    ruvia::task<ruvia::http_response> page(ruvia::context& context, const ultraterimal::server::IdPageQuery&) {
        ultraterimal::server::AccountPageResponse response;
        (void)response.ensure<"items">();
        co_return ultraterimal::server::jsonResponse(context, response);
    }
    ruvia::task<ruvia::http_response> echo(ruvia::context& context, const EchoRequest& body) {
        EchoResponse response;
        response.set<"name">(body.get<"name">().view());
        co_return ultraterimal::server::jsonResponse(context, response);
    }
};
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
std::optional<ruvia::http_set_cookie_view> findCookie(const ruvia::http_response_headers& headers, std::string_view name) {
    for (const auto& header : headers) {
        if (ruvia::http_ascii_equals_ignore_case(header.name(), "Set-Cookie")) {
            const auto cookie = ruvia::parse_set_cookie(header.value());
            if (cookie && cookie->name() == name) {
                return cookie;
            }
        }
    }
    return std::nullopt;
}
} // namespace

int main() {
    try {
        const auto csrfFactory = [csrf = ultraterimal::server::makeBrowserCsrf("https://terminal.example")] { return csrf; };
        ruvia::test_app app;
        app.use_worker_state<ruvia::csrf_middleware>(csrfFactory);
        ruvia::security_headers_config securityHeaders{};
        securityHeaders.strict_transport_security_header_ = ruvia::default_security_header_policy::omit;
        securityHeaders.content_security_policy_ = "default-src 'self'; style-src 'self' 'unsafe-inline'";
        app.use<ruvia::security_headers_middleware>(securityHeaders);
        app.controllers<ResponseController>();
        const auto created = app.dispatch(ruvia::test_request::get("/response-contract/created"));
        require(created.status() == ruvia::http_status::created, "JSON builder lost the selected creation status");
        require(created.header("Content-Type") == "application/json", "JSON media type changed");
        require(created.header("Cache-Control") == "no-store", "JSON response became cacheable");
        require(created.header("X-Content-Type-Options") == "nosniff", "Security headers middleware missing nosniff");
        require(created.body() == "{\"created\":true}", "JSON body changed");
        const auto contract = findCookie(created.headers(), "contract");
        require(contract && contract->value() == "value" && contract->path() == "/" && contract->http_only() && contract->has(ruvia::http_set_cookie_attribute::secure) && contract->same_site() == ruvia::cookie_same_site::strict, "JSON response lost the secure application cookie");
        const auto csrf = findCookie(created.headers(), "XSRF-TOKEN");
        require(csrf && !csrf->value().empty() && !csrf->http_only(), "CSRF middleware did not issue a readable XSRF-TOKEN cookie");
        const auto xsrf = csrf->value();
        const auto replaced = app.dispatch(ruvia::test_request::get("/response-contract/replaced"));
        require(replaced.status() == ruvia::http_status::forbidden, "Replacement error inherited the previous status");
        require(replaced.header("Cache-Control") == "no-store", "Replacement error lost the cache policy");
        const auto missingCsrf = app.dispatch(ruvia::test_request::post("/response-contract/echo").json(R"({"name":"ok"})"));
        require(missingCsrf.status() == ruvia::http_status::forbidden, "CSRF middleware did not block POST without token");
        const auto post = [xsrf](ruvia::test_app& worker, std::string_view json, std::string_view origin = "https://terminal.example") {
            return worker.dispatch(ruvia::test_request::post("/response-contract/echo")
                                       .set_header("Host", "terminal.example")
                                       .set_header("Origin", origin)
                                       .cookie("XSRF-TOKEN", xsrf)
                                       .set_header("X-XSRF-TOKEN", xsrf)
                                       .json(json));
        };
        const auto wrongOrigin = post(app, R"({"name":"ok"})", "https://other.example");
        require(wrongOrigin.status() == ruvia::http_status::forbidden, "CSRF token accepted from an untrusted origin");
        const auto validPost = post(app, R"({"name":"ok"})");
        require(validPost.status() == ruvia::http_status::ok && validPost.body() == "{\"name\":\"ok\"}", "Valid strict_json_body + CSRF POST failed");
        ruvia::test_app otherWorker;
        otherWorker.use_worker_state<ruvia::csrf_middleware>(csrfFactory).controllers<ResponseController>();
        const auto crossWorker = post(otherWorker, R"({"name":"other"})");
        require(crossWorker.status() == ruvia::http_status::ok && crossWorker.body() == R"({"name":"other"})", "CSRF token was not reusable across routes on different workers");
        const auto invalidName = post(app, R"({"name":"a\u0000b"})");
        require(invalidName.status() == ruvia::http_status::bad_request, "strict_json_body did not reject an embedded NUL");
        const auto unknownField = post(app, R"({"name":"ok","extra":1})");
        require(unknownField.status() == ruvia::http_status::bad_request, "strict_json_body did not reject unknown field");
        const auto validQuery = app.dispatch(ruvia::test_request::get("/response-contract/lookup?id=abc"));
        require(validQuery.status() == ruvia::http_status::ok && validQuery.body() == "{\"name\":\"abc\"}", "query_model failed");
        const auto missingQuery = app.dispatch(ruvia::test_request::get("/response-contract/lookup"));
        require(missingQuery.status() == ruvia::http_status::bad_request, "query_model did not reject missing required param");
        const auto first = app.dispatch(ruvia::test_request::get("/response-contract/page"));
        require(first.status() == ruvia::http_status::ok && first.body() == R"({"items":[]})", "An empty final page must omit next_cursor");
        const auto last = app.dispatch(ruvia::test_request::get("/response-contract/page?after=" + std::string(128, 'a')));
        require(last.status() == ruvia::http_status::ok, "Maximum length cursor rejected");
        for (const auto& query : std::array<std::string, 5>{"after=", "after=a%00b", "after=a&after=b", "after=" + std::string(129, 'a'), "cursor=a"}) {
            const auto invalid = app.dispatch(ruvia::test_request::get("/response-contract/page?" + query));
            require(invalid.status() == ruvia::http_status::bad_request, "Malformed page query accepted");
        }
        std::cout << "HTTP status, JSON, CSRF, security headers, strict_json_body and query_model contracts passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
