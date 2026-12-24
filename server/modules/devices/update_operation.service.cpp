#include "update_operation.service.h"

#include <cstdint>
#include <string_view>

#include "common/database.h"
#include "modules/identity/identity.service.h"

namespace ultraterimal::server {
ruvia::task<tl::expected<UpdateOperation, UpdateError>> UpdateOperationService::request(ruvia::db_executor db, const std::string& userId, const std::string& deviceId, const wire::AgentUpdate& release) const {
    co_return co_await db.in_transaction([&](ruvia::db_transaction& tx) -> ruvia::task<tl::expected<UpdateOperation, UpdateError>> {
        // Ownership may change while the HTTP handler reads the manifest. Serialize
        // admission with revocation and other requests, never with remote work.
        const auto devices = co_await tx.query("SELECT id FROM devices WHERE id=? AND owner_id=? AND enrolled AND revoked_at IS NULL FOR UPDATE", deviceId, userId);
        if (devices.empty() || (co_await tx.query("SELECT id FROM users WHERE id=? AND NOT disabled FOR UPDATE", userId)).empty()) {
            co_return tl::unexpected(UpdateError::kForbidden);
        }
        (void)co_await tx.execute("UPDATE agent_update_operations SET status='UNKNOWN',updated_at=UTC_TIMESTAMP(6) WHERE active_device=? AND expires_at<=UTC_TIMESTAMP(6)", deviceId);
        const auto active = co_await tx.query("SELECT operation_id,user_id,version,sha256,package_size FROM agent_update_operations WHERE active_device=? FOR UPDATE", deviceId);
        if (!active.empty()) {
            const auto row = active.front();
            if (dbField<std::string_view>(row[1]) != userId || dbField<std::string_view>(row[2]) != release.version() || dbField<std::string_view>(row[3]) != release.sha256() || dbField<std::uint64_t>(row[4]) != release.size()) {
                co_return tl::unexpected(UpdateError::kBusy);
            }
            co_return UpdateOperation{dbField<std::string>(row[0]), false};
        }
        UpdateOperation operation{randomToken(), true};
        (void)co_await tx.execute("INSERT INTO agent_update_operations(operation_id,user_id,device_id,version,sha256,package_size,status,expires_at) VALUES(?,?,?,?,?,?,'PENDING',UTC_TIMESTAMP(6)+INTERVAL 15 MINUTE)", operation.id, userId, deviceId, release.version(), release.sha256(), release.size());
        (void)co_await tx.execute("INSERT INTO audit_events(user_id,device_id,event_type,success,reason) VALUES(?,?,'device.agent_update.request',true,?)", userId, deviceId, operation.id);
        co_return operation;
    },
                                         kReadCommitted);
}

ruvia::task<void> UpdateOperationService::rejectDispatch(ruvia::db_executor db, const std::string& operationId) const {
    co_await db.in_transaction([&](ruvia::db_transaction& tx) -> ruvia::task<void> {
        const auto changed = co_await tx.execute("UPDATE agent_update_operations SET status='REJECTED',updated_at=UTC_TIMESTAMP(6) WHERE operation_id=? AND status='PENDING'", operationId);
        if (changed.affected_rows()) {
            (void)co_await tx.execute("INSERT INTO audit_events(user_id,device_id,event_type,success,reason) SELECT user_id,device_id,'device.agent_update.result',false,'REJECTED' FROM agent_update_operations WHERE operation_id=?", operationId);
        }
    },
                               kReadCommitted);
}

ruvia::task<UpdateReceipt> UpdateOperationService::record(ruvia::db_executor db, const DeviceIdentity& device, const std::string& agentVersion, const wire::AgentUpdateResult& result) const {
    using Result = wire::AgentUpdateResult;
    std::string_view status;
    switch (result.status()) {
    case Result::STARTED:
        status = "STARTED";
        break;
    case Result::FAILED:
        status = "FAILED";
        break;
    case Result::COMPLETED:
        status = "COMPLETED";
        break;
    case Result::BUSY:
        status = "BUSY";
        break;
    default:
        co_return UpdateReceipt::kRejected;
    }
    co_return co_await db.in_transaction([&](ruvia::db_transaction& tx) -> ruvia::task<UpdateReceipt> {
        const auto authenticated = co_await tx.query("SELECT id FROM devices WHERE id=? AND credential_hash=? AND revoked_at IS NULL FOR UPDATE", device.id, device.credentialHash);
        if (authenticated.empty()) {
            co_return UpdateReceipt::kRejected;
        }
        const auto rows = co_await tx.query("SELECT user_id,status,exit_code,version FROM agent_update_operations WHERE operation_id=? AND device_id=? FOR UPDATE", result.operation_id(), device.id);
        if (rows.empty()) {
            co_return UpdateReceipt::kRejected;
        }
        const auto previous = dbField<std::string_view>(rows[0][1]);
        if (result.status() == Result::STARTED) {
            if (previous == "PENDING") {
                (void)co_await tx.execute("UPDATE agent_update_operations SET status=IF(expires_at>UTC_TIMESTAMP(6),'STARTED','UNKNOWN'),updated_at=UTC_TIMESTAMP(6) WHERE operation_id=?", result.operation_id());
            }
            co_return UpdateReceipt::kProgress;
        }
        // An expired operation can still report its own final result. It never
        // releases another operation's admission or changes an existing result.
        if (previous != "PENDING" && previous != "STARTED" && previous != "UNKNOWN") {
            co_return previous == status&& dbOptional<std::uint32_t>(rows[0][2]) == result.exit_code() ? UpdateReceipt::kAcknowledge : UpdateReceipt::kRejected;
        }
        // An old updater may publish success before restarting the service.
        // Only the HELLO on this authenticated connection proves activation.
        if (result.status() == Result::COMPLETED && agentVersion != dbField<std::string_view>(rows[0][3])) {
            co_return UpdateReceipt::kProgress;
        }
        (void)co_await tx.execute("UPDATE agent_update_operations SET status=?,exit_code=?,updated_at=UTC_TIMESTAMP(6) WHERE operation_id=?", status, result.exit_code(), result.operation_id());
        (void)co_await tx.execute("INSERT INTO audit_events(user_id,device_id,event_type,success,reason) VALUES(?,?,'device.agent_update.result',?,?)", dbField<std::string>(rows[0][0]), device.id, result.status() == Result::COMPLETED, status);
        co_return UpdateReceipt::kAcknowledge;
    },
                                         kReadCommitted);
}
} // namespace ultraterimal::server
