#pragma once
#include <optional>
#include <string>
#include <string_view>

#include <ruvia/context.h>
#include <ruvia/model_json.h>
#include <ruvia/model_schema.h>

namespace ultraterimal::server {
inline bool noNul(const ruvia::model_string& value) noexcept {
    return value.view().find('\0') == std::string_view::npos;
}
inline std::string textValue(const ruvia::model_string& value) {
    return std::string(value.view());
}
inline std::string optionalTextValue(const std::optional<ruvia::model_string>& value) {
    return value ? std::string(value->view()) : std::string{};
}
RUVIA_MODEL(EmptyRequest);
RUVIA_MODEL(IdPageQuery,
            RUVIA_OPTIONAL_FIELD(after, ruvia::model_string, RUVIA_NOT_EMPTY("after cannot be empty"), RUVIA_MAX_BYTES(128, "after too long"), RUVIA_CUSTOM(noNul, "invalid character")));
RUVIA_MODEL(OkResponse, RUVIA_REQUIRED_FIELD(ok, bool));
inline OkResponse okResponse(bool value = true) {
    OkResponse response;
    response.set<"ok">(value);
    return response;
}
template <typename T>
inline ruvia::http_response jsonResponse(ruvia::context& context, const T& value, ruvia::response_options options = {}) {
    context.response_overrides().header("Cache-Control", "no-store");
    return context.json(value, options);
}
} // namespace ultraterimal::server
