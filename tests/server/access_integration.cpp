// Manual integration check against a disposable, migrated MariaDB database.
// Deliberately not registered with CTest/CI. Connection settings arrive on stdin.
#include <algorithm>
#include <chrono>
#include <exception>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <ruvia/byte_view.h>
#include <ruvia/db_client.h>
#include <ruvia/db_executor.h>
#include <ruvia/worker_pool.h>

#include "common/database.h"
#include "config/storage.h"
#include "modules/devices/device.service.h"
#include "modules/identity/identity.service.h"
#include "modules/identity/security.protocol.h"
#include "modules/sessions/session.service.h"
#include "modules/telegram/telegram.service.h"
#include "modules/tokens/token.service.h"
#include "update_operations.h"

using namespace ultraterimal::server;
namespace {
void check(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}
ruvia::task<void> exerciseGatewayRecovery(ruvia::db_executor db, const UserIdentity& owner, const std::string& deviceId, const SessionService& sessions, const DeviceService& devices) {
    const auto previous = randomToken(), current = randomToken();
    check(co_await acquireGatewayLease(db, previous), "Acquire gateway lease");
    check(co_await renewGatewayLease(db, previous), "Gateway lease alive");
    check(!(co_await acquireGatewayLease(db, randomToken())), "Duplicate gateway rejected");
    (void)co_await db.execute("UPDATE gateway_leases SET expires_at=UTC_TIMESTAMP(6)-INTERVAL 1 SECOND WHERE name='gateway' AND owner_id=?", previous);
    check(!(co_await renewGatewayLease(db, previous)), "Expired owner cannot renew");
    check(!(co_await recoverGatewayState(db, previous)), "Expired owner cannot recover");
    check(co_await acquireGatewayLease(db, current), "Take over expired lease");

    SessionRequest request;
    request.userId = owner.id;
    request.deviceId = deviceId;
    request.kind = ultraterimal::wire::SSH;
    request.loginHash = owner.loginHash;
    request.writeControl = true;
    const auto issued = (co_await sessions.create(db, request)).value();
    const auto pending = (co_await devices.createRestart(db, owner.id, deviceId, randomToken(), 123)).value();
    check(!(co_await recoverGatewayState(db, previous)), "Stale gateway cannot run recovery after takeover");
    co_await releaseGatewayLease(db, previous);
    check(co_await renewGatewayLease(db, current), "Stale release must not remove the replacement lease");
    const auto survivingSession = co_await sessions.get(db, owner.id, issued.id);
    const auto survivingRestart = co_await devices.restart(db, owner.id, pending.id);
    check(survivingSession && survivingSession->state == "pending", "Replacement session survives stale recovery");
    check(survivingRestart && survivingRestart->status == "PENDING", "Replacement restart survives stale recovery");
    check(co_await recoverGatewayState(db, current), "Current gateway recovers both types of state");
    const auto closed = co_await sessions.get(db, owner.id, issued.id);
    check(closed && closed->state == "closed" && closed->endReason == "gateway_restarted", "Session restart recovery");
    const auto recovered = co_await devices.restart(db, owner.id, pending.id);
    check(recovered && recovered->status == "UNKNOWN", "Restart recovery");
    co_await releaseGatewayLease(db, current);

    (void)co_await db.execute("UPDATE remote_sessions SET ended_at=UTC_TIMESTAMP(6)-INTERVAL 31 DAY WHERE id=?", issued.id);
    (void)co_await db.execute("UPDATE session_channels SET expires_at=UTC_TIMESTAMP(6)-INTERVAL 8 DAY WHERE session_id=?", issued.id);
    co_await pruneExpiredHistory(db);
    check((co_await sessions.get(db, owner.id, issued.id)).has_value(), "Retained audits keep their session");
    (void)co_await db.execute("UPDATE audit_events SET created_at=UTC_TIMESTAMP(6)-INTERVAL 91 DAY WHERE session_id=?", issued.id);
    co_await pruneExpiredHistory(db);
    check(!(co_await sessions.get(db, owner.id, issued.id)), "Expired audits and their unreferenced session are purged together");
}
ruvia::task<void> exerciseTerminalConcurrency(ruvia::db_executor db, const SessionService& sessions, const UserIdentity& owner, const DeviceIdentity& agent) {
    SessionRequest request;
    request.userId = owner.id;
    request.deviceId = agent.id;
    request.kind = ultraterimal::wire::SSH;
    request.loginHash = owner.loginHash;
    request.writeControl = true;
    std::set<std::string> ids;
    for (int n = 0; n < 17; ++n) {
        const auto issued = co_await sessions.create(db, request);
        check(issued && ids.insert(issued->id).second, "Distinct terminal sessions on one device must coexist");
        const auto& channel = issued->channels.at(0);
        check((co_await sessions.consumeBrowser(db, owner, issued->id, channel.id, channel.purpose, channel.browserTicket)).has_value(), "Concurrent terminal browser ticket");
        check((co_await sessions.consumeAgent(db, agent, issued->id, channel.id, channel.purpose, channel.agentTicket)).has_value(), "Concurrent terminal agent ticket");
        co_await sessions.auditFileTransfer(db, owner.id, agent.id, issued->id, "file.download", true, {});
    }
    const auto audited = co_await db.query(
        "SELECT COUNT(DISTINCT a.session_id) FROM audit_events a JOIN remote_sessions s ON s.id=a.session_id "
        "WHERE a.device_id=? AND a.user_id=? AND s.state='active' AND s.kind=? AND a.event_type='file.download' AND a.success AND a.reason IS NULL",
        agent.id, owner.id, static_cast<int>(ultraterimal::wire::SSH));
    check(dbField<std::size_t>(audited[0][0]) == ids.size(), "A transfer audit was lost or attributed to a different session");
    for (const auto& id : ids) {
        check((co_await sessions.get(db, owner.id, id))->state == "active", "Another SSH request displaced a live terminal");
        check(co_await sessions.close(db, owner.id, id, SessionEnd::kUser), "Close concurrent terminal");
        check(!(co_await sessions.authorized(db, id)), "Closed terminal retained access");
    }
}

ruvia::task<void> exerciseFleet(ruvia::db_executor db, const DeviceService& devices, const UserIdentity& owner, const UserIdentity& other) {
    (void)co_await db.execute("INSERT INTO devices(id,name,credential_hash,owner_id,enrolled) SELECT CONCAT('scale-',seq+1000),'scale',SHA2(CONCAT(?,seq),256),?,false FROM seq_1_to_2049", randomToken(), owner.id);
    (void)co_await db.execute("INSERT INTO device_grants(device_id,user_id) SELECT id,owner_id FROM devices WHERE id LIKE 'scale-%'");
    check((co_await devices.createDevice(db, owner.id, "another device")).has_value(), "Creation after a large fleet");
    std::string after = "scale-";
    int sequence = 1001;
    for (;;) {
        auto page = co_await devices.listPage(db, owner.id, false, after);
        for (const auto& item : page.items) {
            check(item.id == "scale-" + std::to_string(sequence++), "Fleet page skipped or repeated a grant");
        }
        if (!page.nextCursor) {
            break;
        }
        check(page.items.size() == kPageSize && page.nextCursor == page.items.back().id, "Unexpected fleet cursor");
        after = std::move(*page.nextCursor);
    }
    check(sequence == 3050 && (co_await devices.listPage(db, other.id, false, "scale-")).items.empty(), "Incomplete fleet or cross-account leakage");
    DeviceGrant grant{{}, other.username, true, true, false, false, "direct"};
    check(co_await devices.setGrant(db, owner.id, "scale-3049", grant, false), "Last page grant");
    const auto granted = co_await devices.listPage(db, other.id, false, "scale-");
    check(granted.items.size() == 1 && granted.items.front().id == "scale-3049" && !granted.nextCursor, "Last device was not visible to its recipient");
    check(co_await devices.setGrant(db, owner.id, "scale-3049", grant, true), "Last page revoke");
    check((co_await devices.listPage(db, other.id, false, "scale-")).items.empty(), "Revoked device still listed");

    std::vector<std::string> codes;
    for (int n = 1001; n <= 1021; ++n) {
        codes.push_back((co_await devices.createEnrollment(db, owner.id, "scale-" + std::to_string(n))).value());
    }
    const auto replacement = (co_await devices.createEnrollment(db, owner.id, "scale-1001")).value();
    check(!(co_await devices.enrollmentDevice(db, codes.front())), "Replaced enrollment remained valid");
    codes.front() = replacement;
    for (std::size_t n = 0; n < codes.size(); ++n) {
        check((co_await devices.enrollmentDevice(db, codes[n])) == "scale-" + std::to_string(1001 + n), "Independent enrollment was lost or reassigned");
    }
}

ruvia::task<void> exerciseTokenPages(ruvia::db_executor db, const DeviceService& devices, const UserIdentity& owner, const UserIdentity& other) {
    TokenService tokens;
    (void)co_await db.execute("INSERT INTO api_tokens(id,user_id,name,token_prefix,token_hash,scopes) SELECT CONCAT('batch-',seq+1000),?,'test','utm_',SHA2(CONCAT(?,seq),256),'devices:read' FROM seq_1_to_130", owner.id, randomToken());
    check(co_await tokens.revoke(db, owner.id, "batch-1001"), "Revoke fixture token");
    const std::vector<std::string> scopes{std::string(kTokenScopeDevicesRead)};
    const auto foreign = (co_await tokens.create(db, other.id, "private", scopes, {}, {})).value();
    std::vector<std::string> allowed;
    for (int n = 1; n <= 129; ++n) {
        // These are real admin-visible devices without a personal grant.
        allowed.push_back("page-" + std::to_string(1000 + n).substr(1));
        allowed.push_back("scale-" + std::to_string(1000 + n));
    }
    allowed.push_back("zz-nonexistent");
    const auto own = (co_await tokens.create(db, owner.id, "scoped", scopes, std::move(allowed), {})).value();
    const auto first = co_await tokens.list(db, owner.id, {});
    check(first.items.size() == kPageSize && first.items.front().id == "batch-1002" && first.nextCursor == "batch-1129", "Revoked token leaked or token list truncated");
    const auto last = co_await tokens.list(db, owner.id, *first.nextCursor);
    check(last.items.size() == 2 && !last.nextCursor && last.items.front().id == "batch-1130" && last.items.back().id == own.info.id && last.items.back().id != foreign.info.id, "Token page isolation or final row lost");
    const auto token = (co_await tokens.authenticate(db, own.rawToken)).value();
    check(token.allowsDevice("scale-1129") && !token.allowsDevice("scale-1130"), "Scoped token changed on storage round trip");
    co_await tokens.auditToolCall(db, token, "scale-1129", "file_list", true);
    co_await tokens.auditToolCall(db, token, "zz-nonexistent", "file_list", false, "forbidden");
    const auto events = co_await db.query("SELECT device_id,success FROM audit_events WHERE user_id=? AND event_type='mcp.file_list' ORDER BY id DESC LIMIT 2", owner.id);
    check(events.size() == 2 && events[0][0].is_null() && !dbField<bool>(events[0][1]) && dbField<std::string>(events[1][0]) == "scale-1129" && dbField<bool>(events[1][1]), "MCP audit lost the target or skipped an unknown device");
    const auto visible = co_await devices.listPage(db, token.user.id, false, {}, token.deviceIds);
    check(visible.items.size() == kPageSize && visible.items.front().id == "scale-1001" && visible.nextCursor == "scale-1128", "Hidden candidates changed first visible page");
    const auto end = co_await devices.listPage(db, owner.id, false, *visible.nextCursor, token.deviceIds);
    check(end.items.size() == 1 && end.items.front().id == "scale-1129" && !end.nextCursor, "Hidden candidate exposed through lookahead");
    check((co_await devices.listPage(db, owner.id, false, "zzz", token.deviceIds)).items.empty(), "Cursor beyond token scope broadened access");
    check(co_await tokens.revoke(db, owner.id, token.id) && !(co_await tokens.authenticate(db, own.rawToken)), "Revoked scoped token authenticated");
}

ruvia::task<void> exerciseAccountPages(ruvia::db_executor db, const IdentityService& identities, const UserIdentity& owner) {
    (void)co_await db.execute("INSERT INTO users(id,username,password_salt,password_hash,password_iterations) SELECT CONCAT('fixture-',seq),CONCAT('user_',seq),password_salt,password_hash,password_iterations FROM seq_1_to_1001 JOIN users ON id=?", owner.id);
    check(co_await identities.createAccount(db, owner, "after_batch", randomToken(), "user"), "Account creation after bulk import");
    std::size_t fixtures = 0;
    bool found = false;
    std::string after;
    for (;;) {
        const auto page = (co_await identities.accounts(db, owner, after)).value();
        for (const auto& account : page.items) {
            check(account.id > after, "Account page did not advance");
            after = account.id;
            fixtures += account.id.starts_with("fixture-");
            found |= account.username == "after_batch";
        }
        if (!page.nextCursor) {
            break;
        }
        check(*page.nextCursor == after, "Account page cursor not bound to last row");
    }
    check(fixtures == 1001 && found, "Account list truncated");
}

ruvia::task<void> exerciseApprovalPages(ruvia::db_executor db, const TelegramService& telegram, const UserIdentity& owner, const UserIdentity& anotherLogin) {
    (void)co_await db.execute("UPDATE device_grants SET verification_method='telegram' WHERE device_id BETWEEN 'scale-1001' AND 'scale-1129' AND user_id=?", owner.id);
    (void)co_await db.execute("INSERT INTO connection_verifications(id,user_id,device_id,login_token_hash,write_control,grant_revision,requester_telegram_id,bot_generation,state,expires_at) "
                              "SELECT g.device_id,g.user_id,g.device_id,?,true,g.revision,a.telegram_id,b.generation,IF(g.device_id>='scale-1109','pending','consumed'),UTC_TIMESTAMP(6)+INTERVAL 5 MINUTE "
                              "FROM device_grants g JOIN telegram_accounts a ON a.user_id=g.user_id CROSS JOIN telegram_settings b WHERE g.device_id BETWEEN 'scale-1001' AND 'scale-1129' AND g.user_id=?",
                              owner.loginHash, owner.id);
    const auto first = co_await telegram.approvals(db, owner, {});
    check(first.items.size() == kPageSize && first.nextCursor == "scale-1128" && std::ranges::count(first.items, "pending", &ApprovalInfo::state) == 20, "Missing live approvals behind history");
    const auto last = co_await telegram.approvals(db, owner, *first.nextCursor);
    check(!last.nextCursor && last.items.size() == 1 && last.items.front().state == "pending" && last.items.front().id == "scale-1129", "Approval lookahead or live grant lost");
    check((co_await telegram.approvals(db, anotherLogin, {})).items.empty(), "Approval visible to another login");
    (void)co_await db.execute("UPDATE device_grants SET revision=NEXT VALUE FOR grant_revision_sequence WHERE device_id='scale-1129' AND user_id=?", owner.id);
    check((co_await telegram.approvals(db, owner, *first.nextCursor)).items.at(0).state == "cancelled", "Paged approval ignored changed grant");
}

ruvia::task<void> runIntegration(ruvia::db_executor db, const char*& phase) {
    phase = "MariaDB transactions and binary values";
    {
        const std::string text = "Unicode 中文 ' ? ; \\", binary("a\0b\xff", 4);
        const auto values = co_await db.query("SELECT ? AS text_value,? AS binary_value,? AS null_value,? AS number_value", text, ruvia::as_bytes(binary), nullptr, std::int64_t{-123});
        const auto row = values.front();
        const auto rawBytes = row.at("binary_value").raw_bytes();
        check(dbField<std::string_view>(row.at("text_value")) == text && rawBytes && ruvia::as_chars(*rawBytes) == binary && row.at("null_value").is_null() && dbField<int>(row.at("number_value")) == -123, "Prepared values preserve bytes and types");
        co_await db.in_transaction([](ruvia::db_transaction& tx) -> ruvia::task<void> {
            (void)co_await tx.execute("INSERT INTO operation_locks(name) VALUES('rollback_test')");
            co_await tx.rollback();
        },
                                   kReadCommitted);
        struct AbortTransaction {};
        try {
            co_await db.in_transaction([](ruvia::db_transaction& tx) -> ruvia::task<void> {
                (void)co_await tx.execute("INSERT INTO operation_locks(name) VALUES('exception_test')");
                throw AbortTransaction{};
            },
                                       kReadCommitted);
            throw std::runtime_error("Transaction swallowed callback exception");
        } catch (const AbortTransaction&) {
        }
        const auto rolledBack = co_await db.query("SELECT name FROM operation_locks WHERE name IN ('rollback_test','exception_test')");
        check(rolledBack.empty(), "Explicit and exceptional transaction rollback");
    }
    const auto key = randomToken(), password = randomToken();
    IdentityService identities(key);
    DeviceService devices;
    SessionService sessions(key);
    TelegramService telegram(key);
    co_await identities.bootstrap(db, "owner", password);
    auto owner = (co_await identities.login(db, "owner", password)).value();
    check(owner.user.role == "admin", "Bootstrap role");
    check(co_await identities.createAccount(db, owner.user, "guest", password, "user"), "Create account");
    auto guest = (co_await identities.login(db, "guest", password)).value();
    check(!(co_await identities.accounts(db, guest.user, {})) && !(co_await identities.createAccount(db, guest.user, "evil", password, "admin")), "Admin isolation");
    check(!(co_await identities.updateAccount(db, owner.user, owner.user.id, "user", false, {})), "Last admin protection");
    phase = "administrator device ownership transfer";
    const auto transferredDevice = (co_await devices.createDevice(db, owner.user.id, "transfer target")).value();
    const auto obsoleteEnrollment = (co_await devices.createEnrollment(db, owner.user.id, transferredDevice.id)).value();
    check(!(co_await devices.transferOwner(db, guest.user.id, transferredDevice.id, guest.user.id)), "Non-admin ownership transfer rejected");
    check(!(co_await devices.transferOwner(db, owner.user.id, transferredDevice.id, "missing-user")), "Unknown owner rejected");
    check(co_await devices.transferOwner(db, owner.user.id, transferredDevice.id, guest.user.id), "Admin transfers ownership");
    check(!(co_await devices.transferOwner(db, owner.user.id, transferredDevice.id, guest.user.id)), "Unchanged owner rejected");
    check(!(co_await devices.enrollmentDevice(db, obsoleteEnrollment)) && !(co_await devices.createEnrollment(db, owner.user.id, transferredDevice.id)), "Former owner enrollment revoked");
    check((co_await devices.find(db, guest.user.id, transferredDevice.id))->canManage && (co_await devices.rename(db, guest.user.id, transferredDevice.id, "new owner device")), "New owner can manage device");
    check(!(co_await devices.find(db, owner.user.id, transferredDevice.id)) && !(co_await devices.rename(db, owner.user.id, transferredDevice.id, "former owner")), "Former owner loses device access");
    check(co_await devices.transferOwner(db, owner.user.id, transferredDevice.id, owner.user.id), "Admin can transfer device back");
    check(!(co_await devices.find(db, guest.user.id, transferredDevice.id)), "Former target grant revoked");
    phase = "device grants and session binding";
    const auto device = (co_await devices.createDevice(db, owner.user.id, "test device")).value();
    check((co_await devices.listPage(db, guest.user.id, false, {})).items.empty() && !(co_await devices.rename(db, guest.user.id, device.id, "stolen")) && !(co_await devices.createEnrollment(db, guest.user.id, device.id)), "Ownership isolation");
    const auto enrollment = (co_await devices.createEnrollment(db, owner.user.id, device.id)).value();
    check((co_await devices.enrollmentDevice(db, enrollment)) == device.id, "Enrollment target");
    const auto registration = (co_await devices.registerDevice(db, enrollment, "test device")).value();
    phase = "Agent update admission, replay, expiry and durable results";
    co_await exerciseUpdateOperations(db, owner.user.id, device.id);
    phase = "device grants and session binding";
    const auto agent = (co_await devices.authenticate(db, registration.credential)).value();
    check(!(co_await devices.registerDevice(db, enrollment, "replay")), "Enrollment single use");
    check((co_await devices.heartbeat(db, agent)) && (co_await devices.capabilities(db, agent, std::string("a\0b", 3))), "Agent heartbeat and binary capabilities");
    check(co_await devices.rename(db, owner.user.id, device.id, "中文设备"), "Owner rename");
    {
        const auto listed = (co_await devices.listPage(db, owner.user.id, false, {})).items;
        const auto registered = std::ranges::find(listed, device.id, &DeviceInfo::id);
        const auto transferred = std::ranges::find(listed, transferredDevice.id, &DeviceInfo::id);
        check(registered != listed.end() && registered->lastSeen && registered->lastSeen->ends_with('Z'), "Device heartbeat timestamp uses UTC");
        check(transferred != listed.end() && !transferred->lastSeen, "Never-connected device has no last-seen timestamp");
    }
    const auto restartKey = randomToken();
    const auto restart = (co_await devices.createRestart(db, owner.user.id, device.id, restartKey, 123)).value();
    check((co_await devices.createRestart(db, owner.user.id, device.id, restartKey, 123))->id == restart.id, "Restart idempotency");
    ultraterimal::wire::WindowsRestartResult restartResult;
    restartResult.set_operation_id(restart.id);
    restartResult.set_status(ultraterimal::wire::WindowsRestartResult::ACCEPTED);
    check((co_await devices.applyRestartResult(db, agent, restartResult)) && !(co_await devices.applyRestartResult(db, agent, restartResult)), "Restart result single application");
    check((co_await devices.restart(db, owner.user.id, restart.id))->status == "ACCEPTED", "Restart result stored");
    const auto failedRestart = (co_await devices.createRestart(db, owner.user.id, device.id, randomToken(), 123)).value();
    co_await devices.updateRestart(db, failedRestart.id, "FAILED", 5);
    check((co_await devices.restart(db, owner.user.id, failedRestart.id))->status == "FAILED", "Restart dispatch failure");
    phase = "concurrent terminal authorization";
    co_await exerciseTerminalConcurrency(db, sessions, owner.user, agent);
    phase = "gateway lease, guarded restart recovery and history retention";
    co_await exerciseGatewayRecovery(db, owner.user, device.id, sessions, devices);
    phase = "device grants and session binding";
    DeviceGrant grant{{}, "guest", true, false, false, false, "direct"};
    check(!(co_await devices.setGrant(db, owner.user.id, device.id, grant, false)), "Read-only grants are rejected");
    grant.writeControl = true;
    check(co_await devices.setGrant(db, owner.user.id, device.id, grant, false), "Share controlled device");
    check(!(co_await devices.canConfigureWindowsLogin(db, guest.user.id, device.id)) && !(co_await devices.systemRestartPermission(db, guest.user.id, device.id)).value_or(true), "Administrative device permissions");
    SessionRequest request;
    request.userId = guest.user.id;
    request.deviceId = device.id;
    request.kind = ultraterimal::wire::DESKTOP;
    request.loginHash = guest.user.loginHash;
    request.preempt = true;
    request.writeControl = false;
    request.desktopInputContract = 0;
    request.agentInputContractSupported = true;
    check(!(co_await sessions.create(db, request)), "Read-only session requests are rejected");
    check(!(co_await telegram.requestApproval(db, guest.user, device.id, false)), "Read-only approvals are rejected");
    request.writeControl = true;
    request.desktopInputContract = 2;
    auto issued = (co_await sessions.create(db, request)).value();
    const auto secondLogin = (co_await identities.login(db, "guest", password)).value();
    const auto& channel = issued.channels.front();
    check(!(co_await sessions.consumeBrowser(db, secondLogin.user, issued.id, channel.id, channel.purpose, channel.browserTicket)), "Ticket bound to login");
    check((co_await sessions.consumeBrowser(db, guest.user, issued.id, channel.id, channel.purpose, channel.browserTicket)).has_value(), "Valid channel ticket");
    check(!(co_await sessions.consumeBrowser(db, guest.user, issued.id, channel.id, channel.purpose, channel.browserTicket)), "Ticket single use");
    for (const auto& item : issued.channels) {
        if (item.id != channel.id) {
            check((co_await sessions.consumeBrowser(db, guest.user, issued.id, item.id, item.purpose, item.browserTicket)).has_value(), "Remaining browser channels");
        }
        check((co_await sessions.consumeAgent(db, agent, issued.id, item.id, item.purpose, item.agentTicket)).has_value(), "Agent channel ticket");
    }
    check((co_await sessions.get(db, guest.user.id, issued.id))->state == "active", "Session activated after both peers");
    co_await identities.logout(db, guest.token);
    check(!(co_await sessions.authorized(db, issued.id)) && !(co_await sessions.revalidate(db, guest.user.id)).empty(), "Logout terminates session");
    guest = (co_await identities.login(db, "guest", password)).value();
    request.loginHash = guest.user.loginHash;
    issued = (co_await sessions.create(db, request)).value();
    check((co_await devices.setGrant(db, owner.user.id, device.id, grant, false)) && !(co_await sessions.authorized(db, issued.id)), "Grant revision invalidates session");
    (void)co_await sessions.revalidate(db);
    check((co_await devices.setGrant(db, owner.user.id, device.id, grant, true)) && !(co_await sessions.create(db, request)), "Grant revocation");
    check(co_await devices.setGrant(db, owner.user.id, device.id, grant, false), "Grant restoration");
    phase = "Telegram bindings and approvals";
    const TelegramConfig bot{"123456789:abcdefghijklmnopqrstuvwxyz123456789", "validation_bot", randomToken(), randomToken()};
    check(co_await telegram.configure(db, owner.user, bot), "Configure bot storage");
    const auto ownerLink = (co_await telegram.beginBinding(db, owner.user)).value();
    const auto guestLink = (co_await telegram.beginBinding(db, guest.user)).value();
    const auto ownerToken = ownerLink.substr(ownerLink.find("?start=") + 7), guestToken = guestLink.substr(guestLink.find("?start=") + 7);
    check((co_await telegram.bind(db, bot.generation, ownerToken, 10001)).has_value(), "Owner binding");
    check(!(co_await telegram.bind(db, bot.generation, ownerToken, 10002)) && !(co_await telegram.bind(db, bot.generation, guestToken, 10001)), "Binding replay and unique Telegram account");
    auto unboundTelegramGrant = grant;
    unboundTelegramGrant.verificationMethod = "telegram";
    check(!(co_await devices.setGrant(db, owner.user.id, device.id, unboundTelegramGrant, false)), "Owner binding cannot replace missing requester binding");
    check((co_await telegram.bind(db, bot.generation, guestToken, 10002)).has_value(), "Requester binding");
    co_await telegram.unbind(db, owner.user);
    grant.verificationMethod = "telegram";
    check(co_await devices.setGrant(db, owner.user.id, device.id, grant, false), "Requester verification does not require owner Telegram binding");
    check((co_await sessions.create(db, request)).error() == SessionFailure::kApprovalRequired, "Approval cannot be bypassed");
    auto approval = (co_await telegram.requestApproval(db, guest.user, device.id, true)).value();
    check(approval.requesterTelegramId == 10002, "Connection confirmation goes to requester Telegram account");
    check(!(co_await telegram.decide(db, bot.generation, approval.approval.id, 10001, true)), "Device owner cannot confirm requester identity");
    check((co_await telegram.decide(db, bot.generation, approval.approval.id, 10002, true)).has_value(), "Requester confirms own connection");
    check(!(co_await telegram.decide(db, bot.generation, approval.approval.id, 10002, true)), "Callback replay");
    request.approvalId = approval.approval.id;
    issued = (co_await sessions.create(db, request)).value();
    check(!(co_await sessions.create(db, request)), "Approval consumed once");
    (void)co_await sessions.close(db, guest.user.id, issued.id, SessionEnd::kUser);
    approval = (co_await telegram.requestApproval(db, guest.user, device.id, true)).value();
    check((co_await telegram.decide(db, bot.generation, approval.approval.id, 10002, true)).has_value(), "Second approval");
    co_await telegram.unbind(db, guest.user);
    request.approvalId = approval.approval.id;
    check(!(co_await sessions.create(db, request)), "Unbinding invalidates approval");
    const auto reboundOwner = (co_await telegram.beginBinding(db, owner.user)).value();
    check((co_await telegram.bind(db, bot.generation, reboundOwner.substr(reboundOwner.find("?start=") + 7), 10001)).has_value(), "Restore owner personal Telegram binding");
    phase = "Telegram identity verification";
    const auto tgProof = (co_await identities.requestTelegramVerification(db, owner.user, bot.generation)).value();
    check(!(co_await identities.reauthenticate(db, owner.user, {}, {}, tgProof.id)), "Pending Telegram proof rejected");
    check(!(co_await identities.decideTelegramVerification(db, bot.generation, tgProof.id, 10002, true)), "Foreign Telegram identity rejected");
    check((co_await identities.decideTelegramVerification(db, bot.generation, tgProof.id, 10001, true)).has_value(), "Telegram identity approved");
    check(!(co_await identities.reauthenticate(db, guest.user, {}, {}, tgProof.id)), "Telegram proof belongs to requesting account");
    const auto anotherOwnerLogin = (co_await identities.login(db, "owner", password)).value();
    check(!(co_await identities.reauthenticate(db, anotherOwnerLogin.user, {}, {}, tgProof.id)), "Telegram proof belongs to requesting login session");
    check(!(co_await identities.requestTelegramVerification(db, owner.user, bot.generation)), "Telegram confirmation request cooldown");
    check(co_await identities.reauthenticate(db, owner.user, {}, {}, tgProof.id), "Telegram-only operation verification");
    check(!(co_await identities.reauthenticate(db, owner.user, {}, {}, tgProof.id)), "Telegram proof consumed once");
    check(co_await identities.reauthenticate(db, owner.user, password, {}), "Password remains alternative proof");
    phase = "TOTP and recovery codes";
    const auto setup = (co_await identities.changeSecurity(db, guest.user, "begin", password, {})).value();
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const auto code = totpCode(setup.secret, now / 30);
    const auto activated = (co_await identities.changeSecurity(db, guest.user, "confirm", {}, code)).value();
    check(activated.recoveryCodes.size() == 10 && (co_await identities.security(db, guest.user.id)).totp, "Enable TOTP");
    const auto challenge = co_await identities.login(db, "guest", password);
    check(!challenge && challenge.error() == LoginError::kFactorRequired, "Verified password requires second factor");
    const auto invalid = co_await identities.login(db, "guest", "incorrect-password");
    check(!invalid && invalid.error() == LoginError::kInvalidCredentials, "Wrong password never discloses second factor");
    check(!(co_await identities.login(db, "guest", password)) && !(co_await identities.login(db, "guest", password, code)), "TOTP required and replay blocked");
    check(co_await identities.reauthenticate(db, guest.user, password, {}), "Password-only operation proof with TOTP enabled");
    check(!(co_await identities.reauthenticate(db, guest.user, {}, {})), "Empty operation proof rejected");
    check(!(co_await identities.reauthenticate(db, guest.user, password, code)), "Ambiguous operation proof rejected");
    check(!(co_await identities.reauthenticate(db, guest.user, {}, activated.recoveryCodes.front())), "Recovery code not an operation authenticator");
    check(co_await identities.reauthenticate(db, guest.user, {}, totpCode(setup.secret, now / 30 + 1)), "TOTP-only operation proof");
    check(!(co_await identities.reauthenticate(db, guest.user, {}, totpCode(setup.secret, now / 30 + 1))), "Operation TOTP replay rejected");
    check(co_await identities.reauthenticate(db, guest.user, password, {}), "Password proof resets failed attempts");
    check((co_await identities.login(db, "guest", password, activated.recoveryCodes.front())).has_value(), "Recovery login");
    check(!(co_await identities.login(db, "guest", password, activated.recoveryCodes.front())), "Recovery single use");
    phase = "per-user connection verification";
    check(co_await identities.createAccount(db, owner.user, "otpuser", password, "user"), "Create connection OTP user");
    const auto otpUser = (co_await identities.login(db, "otpuser", password)).value();
    const auto otpSetup = (co_await identities.changeSecurity(db, otpUser.user, "begin", password, {})).value();
    const auto connectionStep = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count() / 30;
    check((co_await identities.changeSecurity(db, otpUser.user, "confirm", {}, totpCode(otpSetup.secret, connectionStep - 1))).has_value(), "Bind connection OTP user");
    DeviceGrant otpGrant{{}, "otpuser", true, true, false, false, "totp"};
    check(co_await devices.setGrant(db, owner.user.id, device.id, otpGrant, false), "Per-user TOTP policy");
    auto otpRequest = request;
    otpRequest.userId = otpUser.user.id;
    otpRequest.loginHash = otpUser.user.loginHash;
    otpRequest.approvalId.clear();
    check((co_await sessions.create(db, otpRequest)).error() == SessionFailure::kVerificationRequired, "TOTP connection requires proof");
    otpRequest.verificationCode = totpCode(otpSetup.secret, connectionStep);
    const auto otpSession = (co_await sessions.create(db, otpRequest)).value();
    (void)co_await sessions.close(db, otpUser.user.id, otpSession.id, SessionEnd::kUser);
    check((co_await sessions.create(db, otpRequest)).error() == SessionFailure::kVerificationFailed, "Connection OTP cannot be replayed");
    phase = "five minute reconnect authorization";
    auto reconnectRequest = otpRequest;
    reconnectRequest.preempt = false;
    reconnectRequest.verificationCode.clear();
    reconnectRequest.reconnectSessionId = otpSession.id;
    check((co_await sessions.create(db, reconnectRequest)).error() == SessionFailure::kVerificationRequired, "User close cannot skip verification");
    (void)co_await db.execute("UPDATE remote_sessions SET end_reason='session_failed',ended_at=UTC_TIMESTAMP(6)-INTERVAL 301 SECOND WHERE id=?", otpSession.id);
    check((co_await sessions.create(db, reconnectRequest)).error() == SessionFailure::kVerificationRequired, "Reconnect after five minutes requires verification");
    (void)co_await db.execute("UPDATE remote_sessions SET ended_at=UTC_TIMESTAMP(6)-INTERVAL 299 SECOND WHERE id=?", otpSession.id);
    const auto otherOtpLogin = (co_await identities.login(db, "otpuser", password, totpCode(otpSetup.secret, connectionStep + 1))).value();
    reconnectRequest.loginHash = otherOtpLogin.user.loginHash;
    check((co_await sessions.create(db, reconnectRequest)).error() == SessionFailure::kVerificationRequired, "Reconnect is bound to original login");
    reconnectRequest.loginHash = otpUser.user.loginHash;
    (void)co_await db.execute("UPDATE remote_sessions SET grant_revision=grant_revision-1 WHERE id=?", otpSession.id);
    check((co_await sessions.create(db, reconnectRequest)).error() == SessionFailure::kVerificationRequired, "Changed grant cannot skip verification");
    (void)co_await db.execute("UPDATE remote_sessions SET grant_revision=grant_revision+1,ended_at=UTC_TIMESTAMP(6) WHERE id=?", otpSession.id);
    const auto resumedOtp = (co_await sessions.create(db, reconnectRequest)).value();
    const auto resumedRows = co_await db.query("SELECT reconnect_until IS NOT NULL FROM remote_sessions WHERE id=?", resumedOtp.id);
    check(dbField<bool>(resumedRows[0][0]), "Pending retry inherits fixed reconnect deadline");
    (void)co_await sessions.close(db, otpUser.user.id, resumedOtp.id, SessionEnd::kFailure);
    check((co_await sessions.create(db, reconnectRequest)).error() == SessionFailure::kVerificationRequired, "Reconnect source is single use");
    reconnectRequest.reconnectSessionId = resumedOtp.id;
    (void)co_await db.execute("UPDATE remote_sessions SET reconnect_until=UTC_TIMESTAMP(6)-INTERVAL 1 SECOND WHERE id=?", resumedOtp.id);
    check((co_await sessions.create(db, reconnectRequest)).error() == SessionFailure::kVerificationRequired, "Failed retry cannot extend original deadline");
    (void)co_await db.execute("UPDATE remote_sessions SET reconnect_until=UTC_TIMESTAMP(6)+INTERVAL 5 MINUTE,end_reason='preempted' WHERE id=?", resumedOtp.id);
    check((co_await sessions.create(db, reconnectRequest)).error() == SessionFailure::kVerificationRequired, "Preempted session cannot skip verification");
    DeviceGrant ownPolicy{{}, "owner", true, true, false, false, "telegram"};
    check(co_await devices.setGrant(db, owner.user.id, device.id, ownPolicy, false), "Owner can configure own policy without granular permission flags");
    auto ownerRequest = request;
    ownerRequest.userId = owner.user.id;
    ownerRequest.loginHash = owner.user.loginHash;
    ownerRequest.approvalId.clear();
    check((co_await sessions.create(db, ownerRequest)).error() == SessionFailure::kApprovalRequired, "Owner obeys own grant policy");
    ownPolicy.verificationMethod = "direct";
    check(co_await devices.setGrant(db, owner.user.id, device.id, ownPolicy, false), "Restore owner direct policy");
    phase = "disabled accounts and failure limits";
    check(co_await identities.updateAccount(db, owner.user, guest.user.id, "user", true, {}), "Disable user");
    check(!(co_await identities.authenticate(db, guest.token)) && !(co_await identities.login(db, "guest", password, activated.recoveryCodes[1])), "Disabled user rejected");
    check(co_await identities.createAccount(db, owner.user, "limited", password, "user"), "Rate test account");
    for (int i = 0; i < 5; ++i) {
        check(!(co_await identities.login(db, "limited", "incorrect-password")), "Invalid login");
    }
    check(!(co_await identities.login(db, "limited", password)), "Account cooldown");
    phase = "administrator machine allocation";
    check(co_await identities.createAccount(db, owner.user, "operator", password, "admin"), "Create allocation administrator");
    check(co_await identities.createAccount(db, owner.user, "recipient", password, "user"), "Create allocation recipient");
    const auto operatorLogin = (co_await identities.login(db, "operator", password)).value();
    const auto recipient = (co_await identities.login(db, "recipient", password)).value();
    const auto privateDevice = (co_await devices.createDevice(db, recipient.user.id, "recipient machine")).value();
    check((co_await devices.listPage(db, operatorLogin.user.id, false, {})).items.empty(), "Administrator receives no implicit desktop access");
    check((co_await devices.find(db, operatorLogin.user.id, privateDevice.id, true)).has_value(), "Administrator can discover another owner's machine");
    check((co_await devices.listPage(db, recipient.user.id, true, {})).items.empty() && !(co_await devices.find(db, recipient.user.id, device.id, true)), "Ordinary user cannot request administrative scope");
    check(!(co_await devices.grants(db, recipient.user.id, device.id)), "Ordinary user cannot read another owner's grants");
    DeviceGrant allocation{{}, "recipient", true, true, false, false, "direct"};
    check(co_await devices.setGrant(db, operatorLogin.user.id, device.id, allocation, false), "Administrator assigns another owner's machine");
    check((co_await devices.find(db, recipient.user.id, device.id))->writeControl, "Assigned user receives control");
    check(!(co_await devices.setGrant(db, recipient.user.id, device.id, allocation, false)), "Recipient cannot delegate grants");
    DeviceGrant ownerGrant{{}, "owner", true, true, true, true, "direct"};
    check(!(co_await devices.setGrant(db, operatorLogin.user.id, device.id, ownerGrant, true)), "Administrator cannot remove the owner's grant");
    check(!(co_await devices.canConfigureWindowsLogin(db, recipient.user.id, device.id)), "Connection grant cannot configure credentials");
    check(!(co_await devices.canConfigureWindowsLogin(db, operatorLogin.user.id, device.id)), "Non-owner administrator cannot configure credentials");
    check(co_await devices.canConfigureWindowsLogin(db, owner.user.id, device.id), "Owner can configure credentials");
    allocation.manageCredentials = true;
    check(!(co_await devices.setGrant(db, operatorLogin.user.id, device.id, allocation, false)), "Credential permission cannot be delegated");
    allocation.manageCredentials = false;
    allocation.verificationMethod = "telegram";
    check(!(co_await devices.setGrant(db, operatorLogin.user.id, device.id, allocation, false)), "Device owner binding does not verify an unbound recipient");
    const auto recipientLink = (co_await telegram.beginBinding(db, recipient.user)).value();
    check((co_await telegram.bind(db, bot.generation, recipientLink.substr(recipientLink.find("?start=") + 7), 10003)).has_value(), "Bind recipient Telegram identity");
    check(co_await devices.setGrant(db, operatorLogin.user.id, device.id, allocation, false), "Telegram verification uses the allocated user's binding");
    check((co_await devices.setGrant(db, operatorLogin.user.id, device.id, allocation, true)) && !(co_await devices.find(db, recipient.user.id, device.id)), "Administrator revokes allocation");
    check(co_await identities.updateAccount(db, owner.user, operatorLogin.user.id, "user", false, {}), "Demote administrator");
    check(!(co_await devices.setGrant(db, operatorLogin.user.id, device.id, allocation, false)) && !(co_await devices.grants(db, operatorLogin.user.id, device.id)), "Database role revocation is authoritative");

    phase = "keyset pagination and role isolation";
    // Synthetic primary keys sort after all real d- identifiers in this fixture.
    (void)co_await db.execute("INSERT INTO devices(id,name,credential_hash,owner_id) SELECT CONCAT('page-',LPAD(seq,3,'0')),'page',SHA2(CONCAT(?,seq),256),? FROM seq_1_to_128", randomToken(), owner.user.id);
    const auto full = co_await devices.listPage(db, owner.user.id, true, "page-");
    check(!full.nextCursor && full.items.size() == kPageSize && full.items.front().id == "page-001" && full.items.back().id == "page-128", "Exactly full page needs no trailing empty page");
    (void)co_await db.execute("INSERT INTO devices(id,name,credential_hash,owner_id) VALUES('page-129','page',?,?)", randomToken(), owner.user.id);
    const auto first = co_await devices.listPage(db, owner.user.id, true, "page-");
    check(first.items.size() == kPageSize && first.nextCursor == first.items.back().id, "First page consumed the lookahead row");
    const auto last = co_await devices.listPage(db, owner.user.id, true, *first.nextCursor);
    check(!last.nextCursor && last.items.size() == 1 && last.items.front().id == "page-129", "Cursor repeated or skipped a device");
    check((co_await devices.listPage(db, guest.user.id, true, "page-")).items.empty() && (co_await devices.listPage(db, guest.user.id, false, "page-")).items.empty(), "Pagination bypassed role or grant checks");
    phase = "large fleets, enrollment rotation and grant revocation";
    co_await exerciseFleet(db, devices, owner.user, recipient.user);
    phase = "token pagination and sparse device permissions";
    co_await exerciseTokenPages(db, devices, owner.user, recipient.user);
    phase = "approval pages and login isolation";
    co_await exerciseApprovalPages(db, telegram, owner.user, anotherOwnerLogin.user);
    phase = "large account lists";
    co_await exerciseAccountPages(db, identities, owner.user);

    phase = "local password recovery";
    check(!(co_await identities.resetAdminPassword(db, "otpuser")), "Regular user rejected");
    check((co_await identities.authenticate(db, otherOtpLogin.token)).has_value(), "Failure preserves sessions");
    check(co_await identities.updateAccount(db, owner.user, guest.user.id, "admin", true, {}), "Prepare disabled admin");
    check(!(co_await identities.resetAdminPassword(db, "guest")), "Disabled admin rejected");
    const auto recovery = (co_await identities.changeSecurity(db, otherOtpLogin.user, "recovery", password, {})).value();
    check(co_await identities.updateAccount(db, owner.user, otpUser.user.id, "admin", false, {}), "Promote TOTP user");
    const auto recovered = (co_await identities.resetAdminPassword(db, "otpuser")).value();
    const auto resetChallenge = co_await identities.login(db, "otpuser", recovered);
    check(!resetChallenge && resetChallenge.error() == LoginError::kFactorRequired, "Reset retains TOTP");
    check((co_await identities.login(db, "otpuser", recovered, recovery.recoveryCodes.front())).has_value(), "Recovery codes retained");
    const auto replacement = (co_await identities.resetAdminPassword(db, "owner")).value();
    check(!(co_await identities.authenticate(db, owner.token)) && !(co_await identities.login(db, "owner", password)), "Old session and password revoked");
    check((co_await identities.login(db, "owner", replacement)).value().user.role == "admin", "Reset retains admin role");
}
ruvia::task<void> runWithClient(ruvia::event_loop_ref loop, const DatabaseConfig& database, const char*& phase) {
    ruvia::db_client client(loop, toRuviaDbConfig(database, 2));
    std::exception_ptr failure;
    try {
        co_await client.connect();
        co_await runIntegration(client.executor(), phase);
    } catch (...) {
        failure = std::current_exception();
    }
    co_await client.shutdown();
    if (failure) {
        std::rethrow_exception(failure);
    }
}
} // namespace
int main() {
    const char* phase = "initialization";
    try {
        std::string settings;
        std::getline(std::cin, settings);
        const auto database = parseDatabaseConfig(settings);
        check(!settings.empty(), "Missing test database");
        migrateDatabase(database);
        migrateDatabase(database);
        ruvia::worker_pool pool({.loop_count_ = 1, .queue_capacity_ = 16, .blocking_pool_ = ruvia::blocking_pool_options{.thread_count_ = 1}});
        pool.start();
        const auto loop = pool.loop(0);
        auto submitted = loop.submit(runWithClient(loop, database, phase));
        check(submitted.accepted(), "Cannot submit integration task");
        try {
            std::move(submitted).take_value().take_value();
        } catch (...) {
            pool.join();
            throw;
        }
        pool.join();
        std::cout << "Access integration passed: ownership, roles, grants, login-bound tickets, revocation, requester Telegram verification, TOTP and reconnect\n";
        return 0;
    } catch (const ruvia::db_error& error) {
        std::cerr << "Access integration database error " << error.code().message() << " in phase: " << phase << '\n';
        return 1;
    } catch (const std::exception&) {
        std::cerr << "Access integration failed in phase: " << phase << '\n';
        return 1;
    }
}
