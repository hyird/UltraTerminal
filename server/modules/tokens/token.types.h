#pragma once
#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <ruvia/model_schema.h>

#include "common/http.h"
#include "modules/identity/identity.types.h"

namespace ultraterimal::server {
struct ApiTokenInfo {
    std::string id;
    std::string name;
    std::string prefix;
    std::vector<std::string> scopes;
    std::vector<std::string> deviceIds;
    std::optional<std::string> expiresAt;
    std::optional<std::string> lastUsedAt;
    std::string createdAt;
};

struct CreatedApiToken {
    ApiTokenInfo info;
    std::string rawToken;
};

struct AuthenticatedToken {
    std::string id;
    UserIdentity user;
    std::vector<std::string> scopes;
    // Sorted and unique for membership checks and keyset scans, including legacy tokens.
    std::vector<std::string> deviceIds;

    bool hasScope(std::string_view scope) const noexcept {
        return std::find(scopes.begin(), scopes.end(), scope) != scopes.end();
    }

    bool allowsDevice(std::string_view deviceId) const noexcept {
        return deviceIds.empty() || std::binary_search(deviceIds.begin(), deviceIds.end(), deviceId);
    }
};

enum class TokenCreateError {
    kInvalidInput,
    kUserUnavailable
};

RUVIA_MODEL(CreateTokenRequest,
            RUVIA_REQUIRED_FIELD(name, ruvia::model_string, RUVIA_NOT_EMPTY("name required"), RUVIA_MAX_BYTES(128, "name too long"), RUVIA_CUSTOM(noNul, "invalid character")),
            RUVIA_REQUIRED_FIELD(scopes, ruvia::model_array<ruvia::model_string>),
            RUVIA_OPTIONAL_FIELD(device_ids, ruvia::model_array<ruvia::model_string>),
            RUVIA_OPTIONAL_FIELD(expires_in_days, std::int64_t, RUVIA_NULLABLE));

RUVIA_MODEL(RevokeTokenRequest,
            RUVIA_REQUIRED_FIELD(id, ruvia::model_string, RUVIA_NOT_EMPTY("id required"), RUVIA_MAX_BYTES(128, "id too long"), RUVIA_CUSTOM(noNul, "invalid character")));

RUVIA_MODEL(TokenItem,
            RUVIA_REQUIRED_FIELD(id, ruvia::model_string),
            RUVIA_REQUIRED_FIELD(name, ruvia::model_string),
            RUVIA_REQUIRED_FIELD(prefix, ruvia::model_string),
            RUVIA_REQUIRED_FIELD(scopes, ruvia::model_array<ruvia::model_string>),
            RUVIA_REQUIRED_FIELD(device_ids, ruvia::model_array<ruvia::model_string>),
            RUVIA_OPTIONAL_FIELD(expires_at, ruvia::model_string, RUVIA_NULLABLE, RUVIA_EMIT_NULL),
            RUVIA_OPTIONAL_FIELD(last_used_at, ruvia::model_string, RUVIA_NULLABLE, RUVIA_EMIT_NULL),
            RUVIA_REQUIRED_FIELD(created_at, ruvia::model_string));

RUVIA_MODEL(TokenPageResponse,
            RUVIA_REQUIRED_FIELD(items, ruvia::model_array<TokenItem>),
            RUVIA_OPTIONAL_FIELD(next_cursor, ruvia::model_string));

RUVIA_MODEL(CreateTokenResponse,
            RUVIA_REQUIRED_FIELD(id, ruvia::model_string),
            RUVIA_REQUIRED_FIELD(name, ruvia::model_string),
            RUVIA_REQUIRED_FIELD(prefix, ruvia::model_string),
            RUVIA_REQUIRED_FIELD(token, ruvia::model_string),
            RUVIA_REQUIRED_FIELD(scopes, ruvia::model_array<ruvia::model_string>),
            RUVIA_REQUIRED_FIELD(device_ids, ruvia::model_array<ruvia::model_string>),
            RUVIA_OPTIONAL_FIELD(expires_at, ruvia::model_string, RUVIA_NULLABLE, RUVIA_EMIT_NULL),
            RUVIA_REQUIRED_FIELD(created_at, ruvia::model_string));
} // namespace ultraterimal::server
