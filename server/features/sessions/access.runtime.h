#pragma once

#include <string>

#include <ruvia/context.h>
#include <ruvia/db_installer.h>
#include <ruvia/task.h>

#include "config/server.runtime.h"
#include "features/control/device_dispatch.runtime.h"
#include "features/sessions/session_dispatch.runtime.h"
#include "features/status/status_dispatch.runtime.h"

namespace ultraterimal::server {
inline ruvia::task<void> revalidateAccess(ruvia::context& context, std::string userId = {}) {
    auto& runtime = context.worker_state<ServerRuntime>();
    const auto ended = co_await runtime.sessions.revalidate(ruvia::db(context), userId);
    for (const auto& session : ended) {
        closeDesktopSession(runtime, session.id, DesktopCloseReason::kPermissionRevoked);
        closeTerminalSession(runtime, session.id, TerminalCloseReason::kPermissionRevoked);
        sendDeviceSessionClose(runtime, session.deviceId, session.id, "permission_revoked");
    }
    if (!userId.empty()) {
        publishClusterStatus(runtime, "u:" + userId);
    }
}
} // namespace ultraterimal::server
