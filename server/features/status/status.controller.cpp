#include "status.controller.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <ruvia/db_installer.h>
#include <ruvia/model_json.h>
#include <ruvia/worker_timer.h>

#include "common/task_group.h"
#include "config/server.runtime.h"
#include "device_view.types.h"
#include "features/control/device_dispatch.runtime.h"
#include "status.runtime.h"
#include "status_dispatch.runtime.h"

namespace ultraterimal::server {
namespace {
constexpr auto kHeartbeatInterval = std::chrono::seconds(15);
constexpr std::size_t kMaxEventBytes = 1024 * 1024;

RUVIA_MODEL(StatusTelegramState,
            RUVIA_REQUIRED_FIELD(bot_username, ruvia::model_string),
            RUVIA_REQUIRED_FIELD(telegram_id, ruvia::model_string));
RUVIA_MODEL(AccountEvent,
            RUVIA_REQUIRED_FIELD(type, ruvia::model_string),
            RUVIA_REQUIRED_FIELD(telegram, StatusTelegramState),
            RUVIA_REQUIRED_FIELD(approvals, ruvia::model_array<TelegramApprovalItem>),
            RUVIA_REQUIRED_FIELD(page, std::uint64_t),
            RUVIA_REQUIRED_FIELD(last, bool));
RUVIA_MODEL(PingEvent,
            RUVIA_REQUIRED_FIELD(type, ruvia::model_string));
RUVIA_MODEL(UpsertEvent,
            RUVIA_REQUIRED_FIELD(type, ruvia::model_string),
            RUVIA_REQUIRED_FIELD(device, DeviceListItem));
RUVIA_MODEL(RemoveEvent,
            RUVIA_REQUIRED_FIELD(type, ruvia::model_string),
            RUVIA_REQUIRED_FIELD(id, ruvia::model_string));

template <typename T>
ruvia::task<void> send(ruvia::websocket& socket, const T& event) {
    auto bytes = ruvia::to_json(event);
    if (bytes.size() > kMaxEventBytes) {
        throw std::runtime_error("Status event exceeds limit");
    }
    return socket.text(std::move(bytes), {}, {.timeout_ = kHeartbeatInterval});
}

ruvia::task<bool> sendSnapshot(ruvia::upgraded_context& context, ruvia::websocket& socket, StatusSubscription& subscription) {
    auto& runtime = context.worker_state<ServerRuntime>();
    const auto db = ruvia::db(context);
    std::string afterId;
    std::vector<std::string> deviceIds;
    for (std::uint32_t number = 0; !subscription.closed(); ++number) {
        auto page = co_await runtime.devices.listPage(db, subscription.userId, subscription.administration, std::move(afterId));
        if (subscription.closed()) {
            co_return false;
        }
        deviceIds.clear();
        deviceIds.reserve(page.items.size());
        for (const auto& device : page.items) {
            subscription.trackDevice(device.id);
            deviceIds.push_back(device.id);
        }
        const auto states = co_await queryDeviceOnlineStates(context.worker(), runtime, deviceIds);
        if (!states || subscription.closed()) {
            co_return false;
        }
        co_await send(socket, snapshotEvent(page, number, *states));
        if (!page.nextCursor) {
            co_return !subscription.closed();
        }
        afterId = std::move(*page.nextCursor);
    }
    co_return false;
}

ruvia::task<void> sendAccount(ruvia::upgraded_context& context, ruvia::websocket& socket, const StatusSubscription& subscription, const UserIdentity& user) {
    auto& runtime = context.worker_state<ServerRuntime>();
    const auto db = ruvia::db(context);
    const auto telegram = co_await runtime.telegram.state(db, user.id);
    std::string after;
    for (std::uint64_t number = 0; !subscription.closed(); ++number) {
        auto page = co_await runtime.telegram.approvals(db, user, std::move(after));
        if (subscription.closed()) {
            co_return;
        }
        AccountEvent event;
        event.set<"type">("account").set<"page">(number).set<"last">(!page.nextCursor);
        event.ensure<"telegram">().set<"bot_username">(telegram.botUsername).set<"telegram_id">(telegram.telegramId);
        appendApprovals(event.ensure<"approvals">(), page.items);
        co_await send(socket, event);
        if (!page.nextCursor) {
            co_return;
        }
        after = std::move(*page.nextCursor);
    }
}
ruvia::task<void> writeUpdates(ruvia::upgraded_context& context, ruvia::websocket& socket, StatusSubscription& subscription, ruvia::task_group& scope, bool& awaitingPong) {
    auto& runtime = context.worker_state<ServerRuntime>();
    const auto db = ruvia::db(context);
    const auto token = std::string(context.request().cookie("__Host-ultraterimal").value_or(""));
    const auto authorized = [&](const UserIdentity& user) {
        return user.id == subscription.userId && (!subscription.administration || user.role == "admin");
    };
    co_await sendAccount(context, socket, subscription, context.state().get<UserIdentity>());
    subscription.finishSnapshot();
    std::uint64_t heartbeatTicks = 0;
    while (!scope.stop_requested() && !subscription.closed()) {
        const auto event = co_await subscription.receive(scope.token());
        if (!event || scope.stop_requested() || subscription.closed()) {
            break;
        }
        if (*event == "h") {
            if (++heartbeatTicks % 10 == 0) {
                const auto user = co_await runtime.identities.authenticate(db, token);
                if (!user || !authorized(*user) || subscription.closed()) {
                    break;
                }
            }
            awaitingPong = true;
            PingEvent ping;
            ping.set<"type">("ping");
            co_await send(socket, ping);
            continue;
        }
        const auto user = co_await runtime.identities.authenticate(db, token);
        if (!user || !authorized(*user) || subscription.closed()) {
            break;
        }
        if (event->starts_with("u:")) {
            co_await sendAccount(context, socket, subscription, *user);
        } else if (event->starts_with("d:")) {
            const auto id = std::string(event->substr(2));
            const auto device = co_await runtime.devices.find(db, subscription.userId, id, subscription.administration);
            if (subscription.closed()) {
                break;
            }
            if (device) {
                subscription.trackDevice(id);
                const auto state = co_await queryDeviceOnlineState(context.worker(), runtime, id);
                if (!state || subscription.closed()) {
                    break;
                }
                UpsertEvent upsert;
                upsert.set<"type">("upsert").set<"device">(deviceListItem(*device, *state));
                co_await send(socket, upsert);
            } else if (subscription.forgetDevice(id)) {
                RemoveEvent remove;
                remove.set<"type">("remove").set<"id">(id);
                co_await send(socket, remove);
            }
        }
    }
}
ruvia::task<void> writeStatus(ruvia::upgraded_context& context, ruvia::websocket& socket, StatusSubscription& subscription, ruvia::task_group& scope, bool& awaitingPong) {
    try {
        if (co_await sendSnapshot(context, socket, subscription)) {
            co_await writeUpdates(context, socket, subscription, scope, awaitingPong);
        }
    } catch (const std::exception&) {
        // A failed snapshot or update cannot be resumed on the same stream.
    }
    subscription.close();
    socket.abort();
}
ruvia::task<void> watchStatus(ruvia::websocket& socket, StatusSubscription& subscription, ruvia::task_group& scope, bool& awaitingPong) {
    while (co_await ruvia::sleep_for(socket.worker(), kHeartbeatInterval, scope.token()) == ruvia::sleep_status::elapsed) {
        if (awaitingPong || !subscription.requestHeartbeat()) {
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
    const bool administration = context.request().query("scope").value_or("") == "administration";
    if (administration && identity.role != "admin") {
        co_await socket.close({.code_ = ruvia::websocket_close_code(1008), .reason_ = "Administrator required"});
        co_return;
    }
    auto subscription = runtime.status.subscribe(context.worker(), identity.id, administration);
    bool awaitingPong = false;
    co_await runTaskGroup(
        context.worker(),
        [&](ruvia::task_group& scope) -> ruvia::task<void> {
            scope.spawn(writeStatus(context, socket, *subscription, scope, awaitingPong));
            scope.spawn(watchStatus(socket, *subscription, scope, awaitingPong));
            try {
                while (const auto message = co_await socket.read({.stop_token_ = scope.token()})) {
                    if (!message->is_text() || message->text() != kPong || !awaitingPong) {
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
