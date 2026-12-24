#include "modules/tokens/token.service.h"

#include <algorithm>
#include <array>
#include <string>
#include <string_view>

#include "common/database.h"
#include "common/log.h"
#include "modules/identity/identity.service.h"

namespace ultraterimal::server {
namespace {
constexpr std::array<std::string_view, 6> kAllowedScopes{
    kTokenScopeDevicesRead,
    kTokenScopeFilesRead,
    kTokenScopeFilesWrite,
    kTokenScopeTerminalExec,
    kTokenScopeDesktopRead,
    kTokenScopeDesktopInput,
};

bool validIdentifier(std::string_view value) noexcept {
    return !value.empty() && value.size() <= 128 && std::all_of(value.begin(), value.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
    });
}

void sortUnique(std::vector<std::string>& ids) {
    if (!std::ranges::is_sorted(ids)) {
        std::ranges::sort(ids);
    }
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
}

std::string joinCsv(const std::vector<std::string>& items) {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) {
            out.push_back(',');
        }
        out.append(items[i]);
    }
    return out;
}

std::vector<std::string> splitCsv(std::string_view csv) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start < csv.size()) {
        const std::size_t comma = csv.find(',', start);
        const std::size_t end = comma == std::string_view::npos ? csv.size() : comma;
        if (end > start) {
            out.emplace_back(csv.substr(start, end - start));
        }
        if (comma == std::string_view::npos) {
            break;
        }
        start = comma + 1;
    }
    return out;
}

std::string trimCopy(std::string_view value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
        return {};
    }
    const auto last = value.find_last_not_of(" \t\r\n");
    return std::string(value.substr(first, last - first + 1));
}
} // namespace

bool validApiTokenFormat(std::string_view bearer) noexcept {
    if (!bearer.starts_with("utm_")) {
        return false;
    }
    return validToken(bearer.substr(4));
}

bool validTokenScope(std::string_view scope) noexcept {
    return std::find(kAllowedScopes.begin(), kAllowedScopes.end(), scope) != kAllowedScopes.end();
}

bool normalizeTokenDeviceIds(std::vector<std::string>& deviceIds) {
    if (!std::ranges::all_of(deviceIds, validIdentifier)) {
        return false;
    }
    sortUnique(deviceIds);
    // MariaDB TEXT holds 65,535 bytes. IDs are ASCII; include every CSV separator.
    constexpr std::size_t kDeviceIdsBytes = 65535;
    std::size_t bytes = deviceIds.empty() ? 0 : deviceIds.size() - 1;
    for (const auto& id : deviceIds) {
        bytes += id.size();
        if (bytes > kDeviceIdsBytes) {
            return false;
        }
    }
    return true;
}

ruvia::task<IdPage<ApiTokenInfo>> TokenService::list(ruvia::db_executor db, std::string userId, std::string afterId) const {
    const auto rows = co_await db.query(
        "SELECT id,name,token_prefix,scopes,device_ids,"
        "DATE_FORMAT(expires_at,'%Y-%m-%dT%H:%i:%s.%fZ'),"
        "DATE_FORMAT(last_used_at,'%Y-%m-%dT%H:%i:%s.%fZ'),"
        "DATE_FORMAT(created_at,'%Y-%m-%dT%H:%i:%s.%fZ') "
        "FROM api_tokens WHERE user_id=? AND revoked_at IS NULL AND id>? "
        "ORDER BY id LIMIT ?",
        userId, afterId, kPageSize + 1);
    IdPage<ApiTokenInfo> out;
    const auto count = std::min(rows.size(), kPageSize);
    out.items.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const auto& row = rows[i];
        out.items.push_back(ApiTokenInfo{
            dbField<std::string>(row[0]),
            dbField<std::string>(row[1]),
            dbField<std::string>(row[2]),
            splitCsv(dbField<std::string>(row[3])),
            splitCsv(dbField<std::string>(row[4])),
            dbOptional<std::string>(row[5]),
            dbOptional<std::string>(row[6]),
            dbField<std::string>(row[7]),
        });
    }
    if (rows.size() > count) {
        out.nextCursor = out.items.back().id;
    }
    co_return out;
}

ruvia::task<tl::expected<CreatedApiToken, TokenCreateError>> TokenService::create(
    ruvia::db_executor db, std::string userId, std::string name,
    std::vector<std::string> scopes, std::vector<std::string> deviceIds,
    std::optional<std::int64_t> expiresInDays) const {
    name = trimCopy(name);
    if (name.empty() || name.size() > 128 || name.find('\0') != std::string::npos) {
        co_return tl::unexpected(TokenCreateError::kInvalidInput);
    }
    if (expiresInDays && (*expiresInDays < 1 || *expiresInDays > 3650)) {
        co_return tl::unexpected(TokenCreateError::kInvalidInput);
    }

    std::vector<std::string> normalizedScopes;
    for (const auto& rawScope : scopes) {
        if (!validTokenScope(rawScope)) {
            co_return tl::unexpected(TokenCreateError::kInvalidInput);
        }
        if (std::find(normalizedScopes.begin(), normalizedScopes.end(), rawScope) == normalizedScopes.end()) {
            normalizedScopes.push_back(rawScope);
        }
    }
    if (normalizedScopes.empty()) {
        co_return tl::unexpected(TokenCreateError::kInvalidInput);
    }

    if (!normalizeTokenDeviceIds(deviceIds)) {
        co_return tl::unexpected(TokenCreateError::kInvalidInput);
    }

    co_return co_await db.in_transaction([&userId, &name, &normalizedScopes, &deviceIds, &expiresInDays](ruvia::db_transaction& tx) -> ruvia::task<tl::expected<CreatedApiToken, TokenCreateError>> {
        const auto userRows = co_await tx.query("SELECT id FROM users WHERE id=? AND NOT disabled FOR UPDATE", userId);
        if (userRows.empty()) {
            co_await tx.rollback();
            co_return tl::unexpected(TokenCreateError::kUserUnavailable);
        }

        const std::string tokenId = "tok-" + randomToken();
        const std::string rawSecret = "utm_" + randomToken();
        const std::string prefix = rawSecret.substr(0, 12);
        const std::string hash = tokenHash(rawSecret);
        const std::string scopesCsv = joinCsv(normalizedScopes);
        const std::string devicesCsv = joinCsv(deviceIds);

        const auto inserted = expiresInDays
                                  ? co_await tx.query(
                                        "INSERT INTO api_tokens(id,user_id,name,token_prefix,token_hash,scopes,device_ids,expires_at) "
                                        "VALUES(?,?,?,?,?,?,?,UTC_TIMESTAMP(6)+INTERVAL ? DAY) "
                                        "RETURNING DATE_FORMAT(expires_at,'%Y-%m-%dT%H:%i:%s.%fZ'),DATE_FORMAT(created_at,'%Y-%m-%dT%H:%i:%s.%fZ')",
                                        tokenId, userId, name, prefix, hash, scopesCsv, devicesCsv, *expiresInDays)
                                  : co_await tx.query(
                                        "INSERT INTO api_tokens(id,user_id,name,token_prefix,token_hash,scopes,device_ids,expires_at) "
                                        "VALUES(?,?,?,?,?,?,?,NULL) "
                                        "RETURNING DATE_FORMAT(expires_at,'%Y-%m-%dT%H:%i:%s.%fZ'),DATE_FORMAT(created_at,'%Y-%m-%dT%H:%i:%s.%fZ')",
                                        tokenId, userId, name, prefix, hash, scopesCsv, devicesCsv);

        (void)co_await tx.execute("INSERT INTO audit_events(user_id,event_type,success,reason) VALUES(?,'token.create',true,?)", userId, tokenId.substr(0, 128));
        // Commit issuance before decoding the returned timestamps.
        co_await tx.commit();

        CreatedApiToken created;
        created.rawToken = rawSecret;
        created.info = ApiTokenInfo{
            tokenId,
            name,
            prefix,
            std::move(normalizedScopes),
            std::move(deviceIds),
            dbOptional<std::string>(inserted[0][0]),
            std::nullopt,
            dbField<std::string>(inserted[0][1]),
        };
        co_return created;
    },
                                         kReadCommitted);
}

ruvia::task<bool> TokenService::revoke(ruvia::db_executor db, std::string userId, std::string tokenId) const {
    if (!validIdentifier(tokenId)) {
        co_return false;
    }
    co_return co_await db.in_transaction([&tokenId, &userId](ruvia::db_transaction& tx) -> ruvia::task<bool> {
        const auto updated = co_await tx.execute(
            "UPDATE api_tokens SET revoked_at=UTC_TIMESTAMP(6) "
            "WHERE id=? AND user_id=? AND revoked_at IS NULL",
            tokenId, userId);
        if (updated.affected_rows() == 0) {
            co_await tx.rollback();
            co_return false;
        }
        (void)co_await tx.execute("INSERT INTO audit_events(user_id,event_type,success,reason) VALUES(?,'token.revoke',true,?)", userId, tokenId.substr(0, 128));
        co_return true;
    },
                                         kReadCommitted);
}

ruvia::task<std::optional<AuthenticatedToken>> TokenService::authenticate(ruvia::db_executor db, std::string bearerToken) const {
    if (!validApiTokenFormat(bearerToken)) {
        co_return std::nullopt;
    }
    const std::string hash = tokenHash(bearerToken);
    const auto rows = co_await db.query(
        "SELECT t.id,t.scopes,t.device_ids,u.id,u.username,u.role,"
        "(t.last_used_at IS NULL OR t.last_used_at<=UTC_TIMESTAMP(6)-INTERVAL 60 SECOND) "
        "FROM api_tokens t JOIN users u ON u.id=t.user_id "
        "WHERE t.token_hash=? AND t.revoked_at IS NULL "
        "AND (t.expires_at IS NULL OR t.expires_at>UTC_TIMESTAMP(6)) AND NOT u.disabled",
        hash);
    if (rows.empty()) {
        co_return std::nullopt;
    }
    AuthenticatedToken auth;
    auth.id = dbField<std::string>(rows[0][0]);
    auth.scopes = splitCsv(dbField<std::string>(rows[0][1]));
    auth.deviceIds = splitCsv(dbField<std::string>(rows[0][2]));
    sortUnique(auth.deviceIds);
    auth.user = UserIdentity{
        dbField<std::string>(rows[0][3]),
        dbField<std::string>(rows[0][4]),
        dbField<std::string>(rows[0][5]),
        {},
    };
    if (dbField<bool>(rows[0][6])) {
        try {
            (void)co_await db.execute(
                "UPDATE api_tokens SET last_used_at=UTC_TIMESTAMP(6) "
                "WHERE id=? AND (last_used_at IS NULL OR last_used_at<=UTC_TIMESTAMP(6)-INTERVAL 60 SECOND)",
                auth.id);
        } catch (...) {
        }
    }
    co_return auth;
}

ruvia::task<bool> TokenService::authorizeDevice(ruvia::db_executor db, const AuthenticatedToken& token, std::string deviceId,
                                                std::string_view requiredScope, bool requireWrite) const {
    if (!validIdentifier(deviceId) || !token.hasScope(requiredScope) || !token.allowsDevice(deviceId)) {
        co_return false;
    }
    const bool needDesktop = requiredScope == kTokenScopeDesktopRead || requiredScope == kTokenScopeDesktopInput;
    const bool needSsh = requiredScope == kTokenScopeTerminalExec;
    const auto rows = co_await db.query(
        "SELECT 1 FROM devices d "
        "JOIN users u ON u.id=? "
        "JOIN device_grants g ON g.device_id=d.id AND g.user_id=u.id "
        "WHERE d.id=? AND d.revoked_at IS NULL AND NOT u.disabled "
        "AND (d.owner_id=u.id OR g.verification_method='direct') "
        "AND ((? AND g.desktop) OR (? AND g.ssh) OR (NOT ? AND NOT ? AND (g.desktop OR g.ssh))) "
        "AND (NOT ? OR g.write_control = TRUE)",
        token.user.id, deviceId, needDesktop, needSsh, needDesktop, needSsh, requireWrite);
    co_return !rows.empty();
}

ruvia::task<void> TokenService::auditToolCall(ruvia::db_executor db, const AuthenticatedToken& token, std::string deviceId,
                                              std::string toolName, bool success, std::string reason) const {
    try {
        const std::string event = ("mcp." + toolName).substr(0, 128);
        const std::string boundedReason = reason.substr(0, 128);
        const auto reasonVal = boundedReason.empty() ? ruvia::db_value(nullptr) : ruvia::db_value(std::string_view(boundedReason));
        if (!deviceId.empty() && validIdentifier(deviceId)) {
            (void)co_await db.execute(
                "INSERT INTO audit_events(user_id,device_id,event_type,success,reason) "
                "SELECT ?,d.id,?,?,? FROM (SELECT 1) _ LEFT JOIN devices d ON d.id=? LOCK IN SHARE MODE",
                token.user.id, event, success, reasonVal, deviceId);
            co_return;
        }
        (void)co_await db.execute("INSERT INTO audit_events(user_id,device_id,event_type,success,reason) VALUES(?,NULL,?,?,?)",
                                  token.user.id, event, success, reasonVal);
    } catch (const std::exception&) {
        log::warn("mcp_audit_failed");
    }
}
} // namespace ultraterimal::server
