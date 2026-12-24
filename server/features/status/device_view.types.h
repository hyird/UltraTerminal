#pragma once
#include <cstdint>

#include <ruvia/model_containers.h>
#include <ruvia/model_schema.h>

#include "common/page.types.h"
#include "features/control/control.types.h"
#include "modules/devices/device.types.h"

namespace ultraterimal::server {
inline DeviceListItem deviceListItem(const DeviceInfo& device, const DeviceOnlineState& state) {
    DeviceListItem item;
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
        .set<"capture_available">(state.online && state.captureAvailable)
        .set<"terminal_available">(state.online && state.terminalAvailable)
        .set<"windows_login_available">(state.online && state.windowsLoginAvailable)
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

RUVIA_MODEL(SnapshotEvent,
            RUVIA_REQUIRED_FIELD(type, ruvia::model_string),
            RUVIA_REQUIRED_FIELD(devices, ruvia::model_array<DeviceListItem>),
            RUVIA_REQUIRED_FIELD(page, std::uint32_t),
            RUVIA_REQUIRED_FIELD(last, bool));

RUVIA_MODEL(DeviceListResponse,
            RUVIA_REQUIRED_FIELD(devices, ruvia::model_array<DeviceListItem>),
            RUVIA_OPTIONAL_FIELD(next_cursor, ruvia::model_string));

inline void fillDeviceItems(ruvia::model_array<DeviceListItem>& items, const IdPage<DeviceInfo>& page, const DeviceOnlineStates& states) {
    items.reserve(page.items.size());
    const DeviceOnlineState offline;
    for (const auto& device : page.items) {
        const auto found = states.find(device.id);
        items.push_back(deviceListItem(device, found != states.end() ? found->second : offline));
    }
}

inline DeviceListResponse deviceListResponse(const IdPage<DeviceInfo>& page, const DeviceOnlineStates& states) {
    DeviceListResponse response;
    fillDeviceItems(response.ensure<"devices">(), page, states);
    if (page.nextCursor) {
        response.set<"next_cursor">(*page.nextCursor);
    }
    return response;
}

inline SnapshotEvent snapshotEvent(const IdPage<DeviceInfo>& page, std::uint32_t number, const DeviceOnlineStates& states) {
    SnapshotEvent event;
    event.set<"type">("snapshot").set<"page">(number).set<"last">(!page.nextCursor);
    fillDeviceItems(event.ensure<"devices">(), page, states);
    return event;
}
} // namespace ultraterimal::server
