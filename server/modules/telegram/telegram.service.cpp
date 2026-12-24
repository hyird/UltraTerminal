#include "telegram.service.h"

#include "common/database.h"
#include "modules/identity/identity.entity.h"
#include "modules/identity/security.protocol.h"
#include "telegram.entity.h"

namespace ultraterimal::server {
namespace {
ruvia::task<bool> activeUser(ruvia::db_transaction& tx, const UserIdentity& user, bool admin = false) {
    const auto rows = co_await tx.query("SELECT u.id FROM users u JOIN login_sessions s ON s.user_id=u.id WHERE u.id=? AND s.token_hash=? AND s.expires_at>UTC_TIMESTAMP(6) AND NOT u.disabled AND (NOT ? OR u.role='admin') FOR UPDATE", user.id, user.loginHash, admin);
    co_return !rows.empty();
}
// Connection confirmations are tied to the requester binding, grant revision and login.
constexpr std::string_view kValidApproval =
    " EXISTS (SELECT 1 FROM devices d"
    " JOIN device_grants g ON g.device_id=d.id AND g.user_id=connection_verifications.user_id AND g.revision=connection_verifications.grant_revision"
    " JOIN users u ON u.id=connection_verifications.user_id AND NOT u.disabled"
    " JOIN login_sessions l ON l.token_hash=connection_verifications.login_token_hash AND l.user_id=connection_verifications.user_id AND l.expires_at>UTC_TIMESTAMP(6)"
    " JOIN telegram_accounts r ON r.user_id=connection_verifications.user_id AND r.telegram_id=connection_verifications.requester_telegram_id"
    " JOIN telegram_settings b ON b.generation=connection_verifications.bot_generation"
    " WHERE d.id=connection_verifications.device_id AND d.revoked_at IS NULL"
    " AND (g.desktop OR g.ssh) AND connection_verifications.write_control AND g.write_control AND g.verification_method='telegram'"
    " AND connection_verifications.expires_at>UTC_TIMESTAMP(6))";
} // namespace
ruvia::task<TelegramState> TelegramService::state(ruvia::db_executor db, std::string userId) const {
    TelegramState result;
    if (const auto bot = co_await db.repository<TelegramSettingsEntity>().find_first({})) {
        result.botUsername = bot->get<"bot_username">();
    }
    if (const auto account = co_await db.repository<TelegramAccountEntity>().find_first({.where_ = TelegramAccountEntity::column<"user_id">() == userId})) {
        result.telegramId = std::to_string(account->get<"telegram_id">());
    }
    co_return result;
}
ruvia::task<std::optional<TelegramConfig>> TelegramService::configuration(ruvia::db_executor db) const {
    const auto bot = co_await db.repository<TelegramSettingsEntity>().find_first({});
    if (!bot) {
        co_return std::nullopt;
    }
    co_return TelegramConfig{openSecret(key_, "telegram:token", bot->get<"token">()), bot->get<"bot_username">(), openSecret(key_, "telegram:webhook", bot->get<"webhook_secret">()), bot->get<"generation">()};
}
ruvia::task<bool> TelegramService::configure(ruvia::db_executor db, UserIdentity actor, TelegramConfig config) const {
    co_return co_await db.in_transaction([this, &actor, &config](ruvia::db_transaction& tx) -> ruvia::task<bool> {
        (void)co_await tx.query("SELECT name FROM operation_locks WHERE name='telegram' FOR UPDATE");
        if (!(co_await activeUser(tx, actor, true))) {
            co_await tx.rollback();
            co_return false;
        }
        (void)co_await tx.execute("DELETE FROM telegram_bindings");
        (void)co_await tx.execute("DELETE FROM identity_telegram_verifications");
        (void)co_await tx.execute("DELETE FROM telegram_accounts");
        (void)co_await tx.execute("UPDATE connection_verifications SET state='cancelled' WHERE state IN ('pending','approved')");
        TelegramSettingsEntity settings;
        settings.set<"singleton">(true)
            .set<"token">(sealSecret(key_, "telegram:token", config.token))
            .set<"bot_username">(std::move(config.username))
            .set<"webhook_secret">(sealSecret(key_, "telegram:webhook", config.webhookSecret))
            .set<"generation">(std::move(config.generation));
        (void)co_await tx.repository<TelegramSettingsEntity>().upsert(settings, {.any_unique_key_ = true});
        (void)co_await tx.execute("INSERT INTO audit_events(user_id,event_type,success) VALUES(?,'telegram.configure',true)", actor.id);
        co_return true;
    },
                                         kReadCommitted);
}
ruvia::task<bool> TelegramService::disable(ruvia::db_executor db, UserIdentity actor) const {
    return db.in_transaction([actor = std::move(actor)](ruvia::db_transaction& tx) -> ruvia::task<bool> {
        (void)co_await tx.query("SELECT name FROM operation_locks WHERE name='telegram' FOR UPDATE");
        if (!(co_await activeUser(tx, actor, true))) {
            co_await tx.rollback();
            co_return false;
        }
        (void)co_await tx.execute("DELETE FROM telegram_settings");
        (void)co_await tx.execute("DELETE FROM telegram_bindings");
        (void)co_await tx.execute("DELETE FROM identity_telegram_verifications");
        (void)co_await tx.execute("DELETE FROM telegram_accounts");
        (void)co_await tx.execute("UPDATE connection_verifications SET state='cancelled' WHERE state IN ('pending','approved')");
        (void)co_await tx.execute("INSERT INTO audit_events(user_id,event_type,success) VALUES(?,'telegram.disable',true)", actor.id);
        co_return true;
    },
                             kReadCommitted);
}
ruvia::task<std::optional<std::string>> TelegramService::beginBinding(ruvia::db_executor db, UserIdentity user) const {
    std::string token;
    const auto settings = co_await db.in_transaction([&user, &token](ruvia::db_transaction& tx) -> ruvia::task<std::optional<TelegramSettingsEntity>> {
        (void)co_await tx.query("SELECT name FROM operation_locks WHERE name='telegram' FOR UPDATE");
        if (!(co_await activeUser(tx, user))) {
            co_await tx.rollback();
            co_return std::nullopt;
        }
        if (co_await tx.repository<TelegramAccountEntity>().exists({.where_ = TelegramAccountEntity::column<"user_id">() == user.id})) {
            co_await tx.rollback();
            co_return std::nullopt;
        }
        auto bot = co_await tx.repository<TelegramSettingsEntity>().find_first({});
        if (!bot) {
            co_await tx.rollback();
            co_return std::nullopt;
        }
        token = randomToken();
        (void)co_await tx.execute("DELETE FROM telegram_bindings WHERE user_id=?", user.id);
        (void)co_await tx.execute("INSERT INTO telegram_bindings(token_hash,user_id,login_token_hash,expires_at) VALUES(?,?,?,UTC_TIMESTAMP(6)+INTERVAL 10 MINUTE)", tokenHash(token), user.id, user.loginHash);
        co_return bot;
    },
                                                     kReadCommitted);
    if (!settings) {
        co_return std::nullopt;
    }
    co_return "https://t.me/" + settings->get<"bot_username">() + "?start=" + token;
}
ruvia::task<std::optional<std::string>> TelegramService::bind(ruvia::db_executor db, std::string generation, std::string token, std::int64_t telegramId) const {
    if (!validToken(token) || telegramId <= 0) {
        co_return std::nullopt;
    }
    co_return co_await db.in_transaction([&generation, &token, telegramId](ruvia::db_transaction& tx) -> ruvia::task<std::optional<std::string>> {
        (void)co_await tx.query("SELECT name FROM operation_locks WHERE name='telegram' FOR UPDATE");
        if (!(co_await tx.repository<TelegramSettingsEntity>().exists({.where_ = TelegramSettingsEntity::column<"generation">() == generation}))) {
            co_await tx.rollback();
            co_return std::nullopt;
        }
        const auto rows = co_await tx.query("SELECT b.user_id FROM telegram_bindings b JOIN users u ON u.id=b.user_id JOIN login_sessions s ON s.token_hash=b.login_token_hash AND s.user_id=b.user_id WHERE b.token_hash=? AND b.expires_at>UTC_TIMESTAMP(6) AND s.expires_at>UTC_TIMESTAMP(6) AND NOT u.disabled FOR UPDATE", tokenHash(token));
        if (rows.empty()) {
            co_await tx.rollback();
            co_return std::nullopt;
        }
        auto user = dbField<std::string>(rows[0][0]);
        if (co_await tx.repository<TelegramAccountEntity>().exists({.where_ = TelegramAccountEntity::column<"user_id">() == user || TelegramAccountEntity::column<"telegram_id">() == telegramId})) {
            co_await tx.rollback();
            co_return std::nullopt;
        }
        TelegramAccountEntity account;
        account.set<"user_id">(user).set<"telegram_id">(telegramId);
        (void)co_await tx.repository<TelegramAccountEntity>().insert(account);
        (void)co_await tx.repository<TelegramBindingEntity>().delete_by(TelegramBindingEntity::column<"user_id">() == user);
        (void)co_await tx.execute("INSERT INTO audit_events(user_id,event_type,success) VALUES(?,'telegram.bind',true)", user);
        co_return user;
    },
                                         kReadCommitted);
}
ruvia::task<void> TelegramService::unbind(ruvia::db_executor db, UserIdentity user) const {
    return db.in_transaction([user = std::move(user)](ruvia::db_transaction& tx) -> ruvia::task<void> {
        (void)co_await tx.query("SELECT name FROM operation_locks WHERE name='telegram' FOR UPDATE");
        if (!(co_await activeUser(tx, user))) {
            co_await tx.rollback();
            co_return;
        }
        (void)co_await tx.repository<IdentityTelegramVerificationEntity>().delete_by(IdentityTelegramVerificationEntity::column<"user_id">() == user.id);
        (void)co_await tx.repository<TelegramAccountEntity>().delete_by(TelegramAccountEntity::column<"user_id">() == user.id);
        (void)co_await tx.repository<TelegramBindingEntity>().delete_by(TelegramBindingEntity::column<"user_id">() == user.id);
        (void)co_await tx.execute("UPDATE connection_verifications SET state='cancelled' WHERE user_id=? AND state IN ('pending','approved')", user.id);
        (void)co_await tx.execute("INSERT INTO audit_events(user_id,event_type,success) VALUES(?,'telegram.unbind',true)", user.id);
    },
                             kReadCommitted);
}
ruvia::task<std::optional<ApprovalDispatch>> TelegramService::requestApproval(ruvia::db_executor db, UserIdentity user, std::string deviceId, bool writeControl) const {
    if (!writeControl) {
        co_return std::nullopt;
    }
    co_return co_await db.in_transaction([this, &user, &deviceId, writeControl](ruvia::db_transaction& tx) -> ruvia::task<std::optional<ApprovalDispatch>> {
        const auto devRows = co_await tx.query("SELECT id FROM devices WHERE id=? AND revoked_at IS NULL FOR UPDATE", deviceId);
        if (devRows.empty() || !(co_await activeUser(tx, user))) {
            co_await tx.rollback();
            co_return std::nullopt;
        }
        const auto rows = co_await tx.query("SELECT d.name,g.revision,u.username,r.telegram_id,b.token,b.generation FROM devices d JOIN device_grants g ON g.device_id=d.id AND g.user_id=? JOIN users u ON u.id=g.user_id JOIN telegram_accounts r ON r.user_id=u.id CROSS JOIN telegram_settings b WHERE d.id=? AND (g.desktop OR g.ssh) AND ? AND g.write_control AND g.verification_method='telegram'", user.id, deviceId, writeControl);
        if (rows.empty()) {
            co_await tx.rollback();
            co_return std::nullopt;
        }
        (void)co_await tx.execute("UPDATE connection_verifications SET state='cancelled' WHERE user_id=? AND state IN ('pending','approved') AND expires_at<=UTC_TIMESTAMP(6)", user.id);
        // Bound notification volume per requester, including retries after cancellation.
        const auto recent = co_await tx.query("SELECT count(*) FROM connection_verifications WHERE user_id=? AND created_at>UTC_TIMESTAMP(6)-INTERVAL 1 MINUTE", user.id);
        if (dbField<int>(recent[0][0]) >= 5) {
            co_await tx.rollback();
            co_return std::nullopt;
        }
        const auto existing = co_await tx.query("SELECT id,write_control,TIMESTAMPDIFF(SECOND,'1970-01-01 00:00:00',expires_at) FROM connection_verifications WHERE user_id=? AND device_id=? AND login_token_hash=? AND state='pending'", user.id, deviceId, user.loginHash);
        if (!existing.empty()) {
            ApprovalDispatch result{{dbField<std::string>(existing[0][0]), deviceId, "pending", dbField<bool>(existing[0][1]), dbField<std::int64_t>(existing[0][2])}, {}, {}, {}, 0};
            co_return result;
        }
        (void)co_await tx.execute("UPDATE connection_verifications SET state='cancelled' WHERE user_id=? AND device_id=? AND state IN ('pending','approved')", user.id, deviceId);
        const auto id = randomToken().substr(0, 32);
        const auto inserted = co_await tx.query("INSERT INTO connection_verifications(id,user_id,device_id,login_token_hash,write_control,grant_revision,requester_telegram_id,bot_generation,state,expires_at) VALUES(?,?,?,?,?,?,?,?,'pending',UTC_TIMESTAMP(6)+INTERVAL 5 MINUTE) RETURNING TIMESTAMPDIFF(SECOND,'1970-01-01 00:00:00',expires_at)", id, user.id, deviceId, user.loginHash, writeControl, dbField<std::int64_t>(rows[0][1]), dbField<std::int64_t>(rows[0][3]), dbField<std::string>(rows[0][5]));
        ApprovalDispatch result{{id, deviceId, "pending", writeControl, dbField<std::int64_t>(inserted[0][0])}, openSecret(key_, "telegram:token", dbField<std::string>(rows[0][4])), dbField<std::string>(rows[0][2]), dbField<std::string>(rows[0][0]), dbField<std::int64_t>(rows[0][3])};
        (void)co_await tx.execute("INSERT INTO audit_events(user_id,device_id,event_type,success,reason) VALUES(?,?,'connection.request',true,?)", user.id, deviceId, id);
        co_return result;
    },
                                         kReadCommitted);
}
ruvia::task<void> TelegramService::deliveryFailed(ruvia::db_executor db, std::string id) const {
    ConnectionVerificationEntity failed;
    failed.set<"state">("failed");
    (void)co_await db.repository<ConnectionVerificationEntity>().update(ConnectionVerificationEntity::column<"id">() == id && ConnectionVerificationEntity::column<"state">() == "pending", failed);
}
ruvia::task<std::optional<std::string>> TelegramService::decide(ruvia::db_executor db, std::string generation, std::string id, std::int64_t telegramId, bool accept) const {
    return db.in_transaction([generation = std::move(generation), id = std::move(id), telegramId, accept](ruvia::db_transaction& tx) -> ruvia::task<std::optional<std::string>> {
        const auto sql = "UPDATE connection_verifications SET state=?,decided_at=UTC_TIMESTAMP(6) WHERE id=? AND requester_telegram_id=? AND bot_generation=? AND state='pending' AND " + std::string(kValidApproval);
        const auto changed = co_await tx.execute(sql, accept ? "approved" : "denied", id, telegramId, generation);
        if (changed.affected_rows() == 0) {
            co_await tx.rollback();
            co_return std::nullopt;
        }
        const auto rows = co_await tx.query("SELECT user_id,device_id FROM connection_verifications WHERE id=?", id);
        auto userId = dbField<std::string>(rows[0][0]);
        (void)co_await tx.execute("INSERT INTO audit_events(user_id,device_id,event_type,success,reason) VALUES(?,?,'connection.decide',?,?)", userId, dbField<std::string>(rows[0][1]), accept, id);
        co_return userId;
    },
                             kReadCommitted);
}
ruvia::task<IdPage<ApprovalInfo>> TelegramService::approvals(ruvia::db_executor db, const UserIdentity& user, std::string afterId) const {
    static const auto sql = "SELECT id,device_id,CASE WHEN state IN ('pending','approved') AND NOT " + std::string(kValidApproval) +
                            " THEN 'cancelled' ELSE state END,write_control,TIMESTAMPDIFF(SECOND,'1970-01-01 00:00:00',expires_at)"
                            " FROM connection_verifications WHERE user_id=? AND login_token_hash=? AND id>?"
                            " AND EXISTS (SELECT 1 FROM login_sessions l JOIN users u ON u.id=l.user_id WHERE l.token_hash=connection_verifications.login_token_hash"
                            " AND l.user_id=connection_verifications.user_id AND l.expires_at>UTC_TIMESTAMP(6) AND NOT u.disabled) ORDER BY id LIMIT ?";
    const auto rows = co_await db.query(sql, user.id, user.loginHash, afterId, kPageSize + 1);
    IdPage<ApprovalInfo> result;
    result.items.reserve(rows.size());
    for (const auto& row : rows) {
        if (result.items.size() == kPageSize) {
            result.nextCursor = result.items.back().id;
            break;
        }
        result.items.push_back({dbField<std::string>(row[0]), dbField<std::string>(row[1]), dbField<std::string>(row[2]), dbField<bool>(row[3]), dbField<std::int64_t>(row[4])});
    }
    co_return result;
}
ruvia::task<void> TelegramService::cancel(ruvia::db_executor db, UserIdentity user, std::string id) const {
    (void)co_await db.execute("UPDATE connection_verifications SET state='cancelled' WHERE id=? AND user_id=? AND login_token_hash=? AND state IN ('pending','approved')", id, user.id, user.loginHash);
}
ruvia::task<bool> TelegramService::consumeApproval(ruvia::db_transaction& tx, const SessionRequest& request, std::int64_t revision) {
    if ((request.kind != wire::DESKTOP && request.kind != wire::SSH) || request.approvalId.size() != 32) {
        co_return false;
    }
    const auto sql = "UPDATE connection_verifications SET state='consumed' WHERE id=? AND user_id=? AND device_id=? AND login_token_hash=? AND write_control=? AND grant_revision=? AND state='approved' AND " + std::string(kValidApproval);
    const auto updated = co_await tx.execute(sql, request.approvalId, request.userId, request.deviceId, request.loginHash, request.writeControl, revision);
    co_return updated.affected_rows() != 0;
}
} // namespace ultraterimal::server
