#include "session_dispatch.runtime.h"

#include <utility>

#include "common/log.h"
#include "common/worker_rpc.h"
#include "config/server.runtime.h"
#include "features/control/device_dispatch.runtime.h"

namespace ultraterimal::server {
namespace {
// Only retirement of already admitted resources belongs on this lane. New
// commands go through bounded Web dispatch, never through defer_completion.
template <auto Map, typename Close>
void retire(ServerRuntime& local, const std::string& id, Close close) {
    const auto target = resolveWebWorker(id);
    if (!target.valid()) {
        return; // Worker directory retired after application shutdown.
    }
    auto apply = [id, close = std::move(close)](LiveConnections& live) mutable {
        auto& map = live.*Map;
        if (const auto it = map.find(id); it != map.end()) {
            close(*it->second);
        }
    };
    if (target.is_current()) {
        apply(*local.live);
        return;
    }
    const auto& owner = local.shared->owner(target.id());
    if (!owner.worker.defer_completion([live = owner.live, apply = std::move(apply)]() mutable {
            if (const auto pinned = live.lock()) {
                apply(*pinned);
            }
        })) {
        log::warn("cleanup_worker_retired worker_id={}", target.id());
    }
}
} // namespace
void closeDeviceControl(ServerRuntime& local, const std::string& deviceId) {
    retire<&LiveConnections::controlConnections>(local, deviceId, [](ControlConnection& connection) { connection.close(); });
}
void sendDeviceSessionClose(ServerRuntime& local, const std::string& deviceId, const std::string& sessionId, std::string reason) {
    retire<&LiveConnections::controlConnections>(local, deviceId, [sessionId, reason = std::move(reason)](ControlConnection& connection) mutable {
        wire::Envelope command;
        command.set_session_id(sessionId);
        command.mutable_session_close()->set_reason(std::move(reason));
        if (!connection.enqueue(std::move(command))) {
            connection.close();
        }
    });
}
void closeDesktopSession(ServerRuntime& local, const std::string& sessionId, DesktopCloseReason reason, DesktopCloseOrigin origin) {
    retire<&LiveConnections::desktopSessions>(local, sessionId, [reason, origin](DesktopSession& session) { session.close(reason, origin); });
}
void closeTerminalSession(ServerRuntime& local, const std::string& sessionId, TerminalCloseReason reason) {
    retire<&LiveConnections::terminalSessions>(local, sessionId, [reason](TerminalSession& session) { session.close(reason); });
}
} // namespace ultraterimal::server
