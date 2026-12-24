#include "config/storage.h"

#include <chrono>
#include <filesystem>
#include <stdexcept>

#include <ruvia/model_json.h>

#include "common/database.h"
#include "config/gateway_lease.h"
#include "config/schema.h"
#include "modules/devices/device.service.h"
#include "modules/sessions/session.service.h"

namespace ultraterimal::server {
namespace {
RUVIA_MODEL(DatabaseConfigModel,
            RUVIA_OPTIONAL_FIELD(host, ruvia::model_string),
            RUVIA_OPTIONAL_FIELD(port, std::int64_t),
            RUVIA_OPTIONAL_FIELD(username, ruvia::model_string),
            RUVIA_OPTIONAL_FIELD(password, ruvia::model_string),
            RUVIA_OPTIONAL_FIELD(database, ruvia::model_string),
            RUVIA_OPTIONAL_FIELD(tls_ca, ruvia::model_string));
} // namespace
DatabaseConfig parseDatabaseConfig(std::string_view json) {
    auto parsed = ruvia::parse_json<DatabaseConfigModel>(json, {.reject_unknown_fields_ = true});
    if (!parsed.has_value()) {
        throw std::invalid_argument("Invalid MariaDB configuration");
    }
    const auto model = std::move(*parsed);
    const auto readText = [](const ruvia::model_string& value) {
        const auto view = value.view();
        if (view.size() > 4096 || view.find('\0') != std::string_view::npos) {
            throw std::invalid_argument("Invalid MariaDB setting");
        }
        return std::string(view);
    };
    DatabaseConfig result;
    if (const auto& portValue = model.get<"port">()) {
        if (*portValue < 1 || *portValue > 65535) {
            throw std::invalid_argument("Invalid MariaDB port");
        }
        result.port = static_cast<std::uint16_t>(*portValue);
    }
    if (const auto& host = model.get<"host">()) {
        result.host = readText(*host);
    }
    if (const auto& username = model.get<"username">()) {
        result.username = readText(*username);
    }
    if (const auto& password = model.get<"password">()) {
        result.password = readText(*password);
    }
    if (const auto& database = model.get<"database">()) {
        result.database = readText(*database);
    }
    if (const auto& tlsCa = model.get<"tls_ca">()) {
        result.tlsCa = readText(*tlsCa);
    }
    if (result.username.empty() || result.database.empty() || result.host.empty() || result.database.size() > 64 || result.database.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != std::string_view::npos) {
        throw std::invalid_argument("Invalid MariaDB identity");
    }
    if (result.host != "127.0.0.1" && result.host != "::1" && result.tlsCa.empty()) {
        throw std::invalid_argument("Remote MariaDB requires tls_ca");
    }
    return result;
}
ruvia::db_config toRuviaDbConfig(const DatabaseConfig& config, std::size_t poolSizePerWorker) {
    ruvia::db_config out{};
    out.driver_ = ruvia::db_driver::mariadb;
    out.host_ = config.host;
    out.port_ = config.port;
    out.username_ = config.username;
    out.password_ = config.password;
    out.database_ = config.database;
    out.pool_size_per_worker_ = poolSizePerWorker;
    out.connect_timeout_ = std::chrono::seconds(3);
    out.read_timeout_ = std::chrono::seconds(10);
    out.write_timeout_ = std::chrono::seconds(10);
    out.command_timeout_ = std::chrono::seconds(10);
    out.acquire_timeout_ = std::chrono::seconds(5);
    out.transaction_timeout_ = std::chrono::seconds(30);
    if (!config.tlsCa.empty()) {
        out.tls_.mode_ = ruvia::client_tls_mode::verify_identity;
        out.tls_.ca_file_ = std::filesystem::path(std::u8string(config.tlsCa.begin(), config.tlsCa.end()));
    } else {
        out.tls_.mode_ = ruvia::client_tls_mode::disabled;
    }
    return out;
}
void migrateDatabase(const DatabaseConfig& settings) {
    (void)ruvia::db_migrator::run(toRuviaDbConfig(settings, 1), kSchemaMigrations, {.table_ = "schema_migrations"});
}
ruvia::task<bool> acquireGatewayLease(ruvia::db_executor db, std::string_view ownerId) {
    return db.in_transaction([ownerId = std::string(ownerId)](ruvia::db_transaction& tx) -> ruvia::task<bool> {
        // Lock even the first acquisition: two READ COMMITTED readers could
        // otherwise both see an empty table. Check the time *after* the lock.
        (void)co_await tx.execute("INSERT INTO gateway_leases(name,owner_id,expires_at) VALUES('gateway',?,UTC_TIMESTAMP(6)) ON DUPLICATE KEY UPDATE name='gateway'", ownerId);
        const auto result = co_await tx.execute("UPDATE gateway_leases SET owner_id=?,expires_at=TIMESTAMPADD(SECOND,?,UTC_TIMESTAMP(6)) WHERE name='gateway' AND expires_at<=UTC_TIMESTAMP(6)", ownerId, GatewayLease::kDatabaseLifetime.count());
        co_return result.affected_rows() == 1;
    },
                             kReadCommitted);
}
ruvia::task<bool> recoverGatewayState(ruvia::db_executor db, std::string_view ownerId) {
    return db.in_transaction([ownerId = std::string(ownerId)](ruvia::db_transaction& tx) -> ruvia::task<bool> {
        // Keep takeover and both recovery writes mutually exclusive. MariaDB
        // timestamps are statement-scoped, so recheck after any lock waits.
        constexpr auto ownerQuery = "SELECT 1 FROM gateway_leases WHERE name='gateway' AND owner_id=? AND expires_at>UTC_TIMESTAMP(6) FOR UPDATE";
        const auto owner = co_await tx.query(ownerQuery, ownerId);
        if (owner.empty()) {
            co_return false;
        }
        co_await SessionService::recoverAfterRestart(tx);
        co_await DeviceService::recoverRestarts(tx);
        const auto stillOwned = co_await tx.query(ownerQuery, ownerId);
        if (stillOwned.empty()) {
            co_await tx.rollback();
            co_return false;
        }
        co_return true;
    },
                             kReadCommitted);
}
ruvia::task<bool> renewGatewayLease(ruvia::db_executor db, const std::string& ownerId) {
    const auto result = co_await db.execute("UPDATE gateway_leases SET expires_at=TIMESTAMPADD(SECOND,?,UTC_TIMESTAMP(6)) WHERE name='gateway' AND owner_id=? AND expires_at>UTC_TIMESTAMP(6)", GatewayLease::kDatabaseLifetime.count(), ownerId);
    co_return result.affected_rows() == 1;
}
ruvia::task<void> releaseGatewayLease(ruvia::db_executor db, const std::string& ownerId) {
    (void)co_await db.repository<GatewayLeaseEntity>().delete_by(GatewayLeaseEntity::column<"name">() == "gateway" && GatewayLeaseEntity::column<"owner_id">() == ownerId);
}
ruvia::task<void> pruneExpiredHistory(ruvia::db_executor db) {
    (void)co_await db.execute("DELETE FROM session_channels WHERE expires_at<UTC_TIMESTAMP(6)-INTERVAL 7 DAY LIMIT 1000");
    (void)co_await db.execute("DELETE FROM connection_verifications WHERE expires_at<UTC_TIMESTAMP(6)-INTERVAL 7 DAY LIMIT 1000");
    (void)co_await db.execute("DELETE FROM identity_telegram_verifications WHERE expires_at<UTC_TIMESTAMP(6)-INTERVAL 7 DAY LIMIT 1000");
    (void)co_await db.execute("DELETE FROM enrollment_codes WHERE expires_at<UTC_TIMESTAMP(6)-INTERVAL 7 DAY LIMIT 1000");
    (void)co_await db.execute("DELETE FROM login_sessions WHERE expires_at<UTC_TIMESTAMP(6)-INTERVAL 7 DAY LIMIT 1000");
    (void)co_await db.execute("DELETE FROM telegram_bindings WHERE expires_at<UTC_TIMESTAMP(6)-INTERVAL 1 DAY LIMIT 1000");
    (void)co_await db.execute("DELETE FROM api_tokens WHERE (revoked_at IS NOT NULL AND revoked_at<UTC_TIMESTAMP(6)-INTERVAL 30 DAY) OR (expires_at IS NOT NULL AND expires_at<UTC_TIMESTAMP(6)-INTERVAL 30 DAY) LIMIT 1000");
    (void)co_await db.execute("DELETE FROM restart_operations WHERE status<>'PENDING' AND updated_at<UTC_TIMESTAMP(6)-INTERVAL 30 DAY LIMIT 1000");
    (void)co_await db.execute("UPDATE agent_update_operations SET status='UNKNOWN',updated_at=UTC_TIMESTAMP(6) WHERE status IN ('PENDING','STARTED') AND expires_at<=UTC_TIMESTAMP(6) LIMIT 1000");
    (void)co_await db.execute("DELETE FROM agent_update_operations WHERE active_device IS NULL AND updated_at<UTC_TIMESTAMP(6)-INTERVAL 90 DAY LIMIT 1000");
    (void)co_await db.execute("DELETE FROM audit_events WHERE created_at<UTC_TIMESTAMP(6)-INTERVAL 90 DAY LIMIT 1000");
    // Both child tables have bounded purge batches; a retained audit record
    // or a backlog of expired channels must not block the whole session batch.
    (void)co_await db.execute("DELETE FROM remote_sessions WHERE state='closed' AND ended_at<UTC_TIMESTAMP(6)-INTERVAL 30 DAY AND NOT EXISTS (SELECT 1 FROM session_channels WHERE session_id=remote_sessions.id) AND NOT EXISTS (SELECT 1 FROM audit_events WHERE session_id=remote_sessions.id) LIMIT 1000");
}
} // namespace ultraterimal::server
