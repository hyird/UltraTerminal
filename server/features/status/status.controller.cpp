#include "status.controller.h"

#include <chrono>
#include <exception>
#include <set>
#include <stdexcept>

#include <ruvia/model_json.h>
#include <ruvia/worker_timer.h>

#include "common/task_scope.h"

namespace ultraterimal::server {
namespace {
RUVIA_MODEL(StatusDeviceItem,
            RUVIA_OPTIONAL_FIELD(agent_version, ruvia::string, RUVIA_NULLABLE, RUVIA_EMIT_NULL),
            RUVIA_REQUIRED_FIELD(id, ruvia::string),
            RUVIA_REQUIRED_FIELD(name, ruvia::string),
            RUVIA_REQUIRED_FIELD(platform, ruvia::string),
            RUVIA_REQUIRED_FIELD(owner_username, ruvia::string),
            RUVIA_REQUIRED_FIELD(online, bool),
            RUVIA_REQUIRED_FIELD(capture_available, bool),
            RUVIA_REQUIRED_FIELD(terminal_available, bool),
            RUVIA_REQUIRED_FIELD(windows_login_available, bool),
            RUVIA_REQUIRED_FIELD(enrolled, bool),
            RUVIA_REQUIRED_FIELD(can_manage, bool),
            RUVIA_REQUIRED_FIELD(desktop, bool),
            RUVIA_REQUIRED_FIELD(write_control, bool),
            RUVIA_REQUIRED_FIELD(verification_method, ruvia::string),
            RUVIA_REQUIRED_FIELD(manage_credentials, bool),
            RUVIA_OPTIONAL_FIELD(last_seen, ruvia::string, RUVIA_NULLABLE, RUVIA_EMIT_NULL));
RUVIA_MODEL(StatusApprovalItem,
            RUVIA_REQUIRED_FIELD(id, ruvia::string),
            RUVIA_REQUIRED_FIELD(device_id, ruvia::string),
            RUVIA_REQUIRED_FIELD(state, ruvia::string),
            RUVIA_REQUIRED_FIELD(write_control, bool),
            RUVIA_REQUIRED_FIELD(expires_at, std::int64_t));
RUVIA_MODEL(StatusTelegramState,
            RUVIA_REQUIRED_FIELD(bot_username, ruvia::string),
            RUVIA_REQUIRED_FIELD(telegram_id, ruvia::string));
RUVIA_MODEL(AccountEvent,
            RUVIA_REQUIRED_FIELD(type, ruvia::string),
            RUVIA_REQUIRED_FIELD(telegram, StatusTelegramState),
            RUVIA_REQUIRED_FIELD(approvals, ruvia::array<StatusApprovalItem>));
RUVIA_MODEL(SnapshotEvent,
            RUVIA_REQUIRED_FIELD(type, ruvia::string),
            RUVIA_REQUIRED_FIELD(devices, ruvia::array<StatusDeviceItem>));
RUVIA_MODEL(PingEvent,
            RUVIA_REQUIRED_FIELD(type, ruvia::string));
RUVIA_MODEL(UpsertEvent,
            RUVIA_REQUIRED_FIELD(type, ruvia::string),
            RUVIA_REQUIRED_FIELD(device, StatusDeviceItem));
RUVIA_MODEL(RemoveEvent,
            RUVIA_REQUIRED_FIELD(type, ruvia::string),
            RUVIA_REQUIRED_FIELD(id, ruvia::string));

StatusDeviceItem deviceModel(const DeviceInfo& device, const DeviceOnlineState& state) {
    StatusDeviceItem item;
    if (state.online && !state.agentVersion.empty()) {
        item.set<"agent_version">(state.agentVersion);
    } else if (device.agentVersion && !device.agentVersion->empty()) {
        item.set<"agent_version">(*device.agentVersion);
    } else {
        item.set_null<"agent_version">();
    }
    item.set<"id">(device.id)
        .set<"name">(device.name)
        .set<"platform">(state.online && !state.platform.empty() ? state.platform : device.platform)
        .set<"owner_username">(device.ownerUsername)
        .set<"online">(state.online)
        .set<"capture_available">(state.online ? state.captureAvailable : false)
        .set<"terminal_available">(state.online ? state.terminalAvailable : false)
        .set<"windows_login_available">(state.online ? state.windowsLoginAvailable : false)
        .set<"enrolled">(device.enrolled)
        .set<"can_manage">(device.canManage)
        .set<"desktop">(device.desktop)
        .set<"write_control">(device.writeControl)
        .set<"verification_method">(device.verificationMethod)
        .set<"manage_credentials">(device.manageCredentials);
    if (device.lastSeen) {
        item.set<"last_seen">(*device.lastSeen);
    } else {
        item.set_null<"last_seen">();
    }
    return item;
}
template <typename T>
ruvia::task<void> send(ruvia::websocket& socket, const T& event) {
    auto bytes = ruvia::to_json(event);
    if (bytes.size() > 1024 * 1024) {
        throw std::runtime_error("Device snapshot exceeds limit");
    }
    return socket.text(std::move(bytes));
}
ruvia::task<void> sendAccount(ruvia::upgraded_context& context, ruvia::websocket& socket, const UserIdentity& user) {
    auto& runtime = context.worker_state<ServerRuntime>();
    const auto telegram = co_await runtime.telegram.state(ruvia::db(context), user.id);
    const auto approvals = co_await runtime.telegram.approvals(ruvia::db(context), user);
    AccountEvent event;
    event.set<"type">("account");
    auto& tg = event.ensure<"telegram">();
    tg.set<"bot_username">(telegram.botUsername).set<"telegram_id">(telegram.telegramId);
    auto& items = event.ensure<"approvals">();
    for (const auto& a : approvals) {
        StatusApprovalItem item;
        item.set<"id">(a.id).set<"device_id">(a.deviceId).set<"state">(a.state).set<"write_control">(a.writeControl).set<"expires_at">(a.expiresAt);
        items.push_back(std::move(item));
    }
    co_await send(socket, event);
}
ruvia::task<void> writeStatus(ruvia::upgraded_context& context, ruvia::websocket& socket, StatusSubscription& subscription, ruvia::task_scope& scope, bool& awaitingPong) {
    try {
        auto& runtime = context.worker_state<ServerRuntime>();
        const auto token = std::string(context.request().cookie("__Host-ultraterimal").value_or(""));
        const bool administration = context.request().query("scope").value_or("") == "administration";
        if (administration && context.state().get<UserIdentity>().role != "admin") {
            throw std::runtime_error("Administrator required");
        }
        const auto devices = co_await runtime.devices.list(ruvia::db(context), subscription.userId, administration);
        std::vector<std::string> deviceIds;
        deviceIds.reserve(devices.size());
        for (const auto& device : devices) {
            deviceIds.push_back(device.id);
        }
        const auto onlineStates = co_await queryDeviceOnlineStates(context.worker(), runtime, deviceIds);
        std::set<std::string> visible;
        SnapshotEvent snapshot;
        snapshot.set<"type">("snapshot");
        auto& list = snapshot.ensure<"devices">();
        for (const auto& device : devices) {
            visible.insert(device.id);
            subscription.setVisibleDevice(device.id, true);
            const auto foundState = onlineStates.find(device.id);
            list.push_back(deviceModel(device, foundState != onlineStates.end() ? foundState->second : DeviceOnlineState{}));
        }
        co_await send(socket, snapshot);
        co_await sendAccount(context, socket, context.state().get<UserIdentity>());
        std::uint64_t heartbeatTicks = 0;
        while (!scope.stop_requested()) {
            const auto event = co_await subscription.receive(scope.token());
            if (!event || scope.stop_requested() || subscription.closed()) {
                break;
            }
            if (*event == "h") {
                if (++heartbeatTicks % 10 == 0) {
                    const auto user = co_await runtime.identities.authenticate(ruvia::db(context), token);
                    if (!user || user->id != subscription.userId || (administration && user->role != "admin") || subscription.closed()) {
                        break;
                    }
                }
                awaitingPong = true;
                PingEvent ping;
                ping.set<"type">("ping");
                co_await send(socket, ping);
                continue;
            }
            const auto user = co_await runtime.identities.authenticate(ruvia::db(context), token);
            if (!user || user->id != subscription.userId || (administration && user->role != "admin") || subscription.closed()) {
                break;
            }
            if (event->starts_with("u:")) {
                co_await sendAccount(context, socket, *user);
            } else if (event->starts_with("d:")) {
                const auto id = event->substr(2);
                const auto device = co_await runtime.devices.find(ruvia::db(context), subscription.userId, id, administration);
                if (scope.stop_requested() || subscription.closed()) {
                    break;
                }
                if (device) {
                    if (!visible.contains(id) && visible.size() >= 1000) {
                        break;
                    }
                    visible.insert(id);
                    subscription.setVisibleDevice(id, true);
                    const auto state = co_await queryDeviceOnlineState(context.worker(), runtime, id);
                    UpsertEvent upsert;
                    upsert.set<"type">("upsert").set<"device">(deviceModel(*device, state));
                    co_await send(socket, upsert);
                } else if (visible.erase(id)) {
                    subscription.setVisibleDevice(id, false);
                    RemoveEvent remove;
                    remove.set<"type">("remove").set<"id">(id);
                    co_await send(socket, remove);
                }
            }
        }
    } catch (const std::exception&) {
    }
    subscription.close();
    socket.abort();
}
ruvia::task<void> watchStatus(ruvia::websocket& socket, StatusSubscription& subscription, ruvia::task_scope& scope, bool& awaitingPong) {
    while (co_await ruvia::sleep_for(socket.worker(), std::chrono::seconds(15), scope.token()) == ruvia::sleep_status::elapsed) {
        if (awaitingPong || subscription.hasPending("h") || !subscription.enqueue("h")) {
            subscription.close();
            socket.abort();
            break;
        }
    }
}
} // namespace
ruvia::task<void> StatusController::events(ruvia::upgraded_context& context, ruvia::websocket& socket) {
    auto& runtime = context.worker_state<ServerRuntime>();
    const auto& identity = context.state().get<UserIdentity>();
    const bool administration = context.request().query("scope").value_or("") == "administration" && identity.role == "admin";
    auto subscription = runtime.status.subscribe(context.worker(), identity.id, administration, runtime.shared->statusSubscribers);
    if (!subscription) {
        co_await socket.close({.code_ = ruvia::websocket_close_code(1008), .reason_ = "Status subscription limit"});
        co_return;
    }
    bool awaitingPong = false;
    co_await runTaskScope(
        context.worker(),
        [&](ruvia::task_scope& scope) -> ruvia::task<void> {
            scope.spawn(writeStatus(context, socket, *subscription, scope, awaitingPong));
            scope.spawn(watchStatus(socket, *subscription, scope, awaitingPong));
            try {
                while (const auto message = co_await socket.read({.stop_token_ = scope.token()})) {
                    if (!message->is_text() || message->text() != "{\"type\":\"pong\"}" || !awaitingPong) {
                        break;
                    }
                    awaitingPong = false;
                }
            } catch (const std::exception&) {
            }
            subscription->close();
            socket.abort();
        },
        [&] {
            subscription->close();
            socket.abort();
        });
}
} // namespace ultraterimal::server
