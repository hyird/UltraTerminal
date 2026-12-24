#pragma once

#include <stdexcept>
#include <string>

#include "common/database.h"
#include "modules/devices/update_operation.service.h"
#include "modules/identity/identity.service.h"

namespace ultraterimal::server {
inline ruvia::task<void> exerciseUpdateOperations(ruvia::db_executor db, const std::string& userId, const std::string& deviceId) {
    auto require = [](bool ok, const char* message) {
        if (!ok) {
            throw std::runtime_error(message);
        }
    };
    UpdateOperationService updates;
    const auto auth = co_await db.query("SELECT credential_hash FROM devices WHERE id=?", deviceId);
    DeviceIdentity device{deviceId, dbField<std::string>(auth[0][0])};
    wire::AgentUpdate release;
    release.set_version("2.0.1");
    release.set_sha256(randomToken());
    release.set_size(1024);
    const auto forbidden = co_await updates.request(db, randomToken(), deviceId, release);
    require(!forbidden && forbidden.error() == UpdateError::kForbidden, "Update requires current ownership");
    const auto first = (co_await updates.request(db, userId, deviceId, release)).value();
    const auto duplicate = (co_await updates.request(db, userId, deviceId, release)).value();
    require(first.created && !duplicate.created && first.id == duplicate.id, "Duplicate requests must not dispatch twice");
    release.set_sha256(randomToken());
    const auto changed = co_await updates.request(db, userId, deviceId, release);
    require(!changed && changed.error() == UpdateError::kBusy, "Changed release must not reuse an active operation");
    wire::AgentUpdateResult result;
    result.set_operation_id(first.id);
    result.set_status(wire::AgentUpdateResult::STARTED);
    const std::string oldVersion = "2.0.0";
    require((co_await updates.record(db, device, oldVersion, result)) == UpdateReceipt::kProgress, "STARTED must not be acknowledged");
    result.set_status(wire::AgentUpdateResult::COMPLETED);
    require((co_await updates.record(db, device, oldVersion, result)) == UpdateReceipt::kProgress, "Old process acknowledged a new installation");
    const auto unconfirmed = co_await db.query("SELECT status,active_device,exit_code FROM agent_update_operations WHERE operation_id=?", first.id);
    require(dbField<std::string_view>(unconfirmed[0][0]) == "STARTED" && dbField<std::string_view>(unconfirmed[0][1]) == deviceId && !dbOptional<int>(unconfirmed[0][2]), "Premature completion released admission");
    (void)co_await db.execute("UPDATE agent_update_operations SET expires_at=UTC_TIMESTAMP(6)-INTERVAL 1 SECOND WHERE operation_id=?", first.id);
    const auto next = (co_await updates.request(db, userId, deviceId, release)).value();
    require(next.created && first.id != next.id, "Expired operation must release admission");
    result.set_exit_code(3010);
    DeviceIdentity wrong{device.id, randomToken()};
    require((co_await updates.record(db, wrong, release.version(), result)) == UpdateReceipt::kRejected, "Wrong credential received an ACK");
    wrong = {"d-" + randomToken(), device.credentialHash};
    require((co_await updates.record(db, wrong, release.version(), result)) == UpdateReceipt::kRejected, "Wrong device received an ACK");
    require((co_await updates.record(db, device, oldVersion, result)) == UpdateReceipt::kProgress, "Reboot-required code bypassed version confirmation");
    require((co_await updates.record(db, device, release.version(), result)) == UpdateReceipt::kAcknowledge, "Late terminal result was lost");
    const std::string laterVersion = "2.0.2";
    require((co_await updates.record(db, device, laterVersion, result)) == UpdateReceipt::kAcknowledge, "Lost ACK not recoverable after a subsequent upgrade");
    result.set_status(wire::AgentUpdateResult::FAILED);
    require((co_await updates.record(db, device, laterVersion, result)) == UpdateReceipt::kRejected, "Contradictory terminal result replaced success");
    const auto events = co_await db.query("SELECT count(*) FROM audit_events WHERE device_id=? AND event_type='device.agent_update.result' AND success", deviceId);
    require(dbField<int>(events[0][0]) == 1, "Duplicate terminal auditing");
    const auto pending = (co_await updates.request(db, userId, deviceId, release)).value();
    require(!pending.created && pending.id == next.id, "Late result disturbed the current update");
    co_await updates.rejectDispatch(db, next.id);
    const auto retry = (co_await updates.request(db, userId, deviceId, release)).value();
    require(retry.created && retry.id != next.id, "Rejected handoff retained admission");
    result.set_operation_id(retry.id);
    result.set_status(wire::AgentUpdateResult::BUSY);
    result.set_exit_code(0);
    require((co_await updates.record(db, device, oldVersion, result)) == UpdateReceipt::kAcknowledge, "Agent busy is a terminal outcome");
    const auto failed = (co_await updates.request(db, userId, deviceId, release)).value();
    result.set_operation_id(failed.id);
    result.set_status(wire::AgentUpdateResult::FAILED);
    result.set_exit_code(1603);
    require((co_await updates.record(db, device, oldVersion, result)) == UpdateReceipt::kAcknowledge, "Agent failure was not recorded");
    const auto state = co_await db.query("SELECT status,exit_code FROM agent_update_operations WHERE operation_id=?", failed.id);
    require(dbField<std::string_view>(state[0][0]) == "FAILED" && dbField<int>(state[0][1]) == 1603, "Installer exit code lost");
}
} // namespace ultraterimal::server
