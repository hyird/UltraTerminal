#pragma once
#include <atomic>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>

#include <ruvia/worker_ref.h>

#include "features/control/control.runtime.h"
#include "features/desktop/desktop.runtime.h"
#include "features/file/file.runtime.h"
#include "features/mcp/snapshot.runtime.h"
#include "features/status/status.runtime.h"
#include "features/terminal/terminal.runtime.h"
#include "modules/devices/device.service.h"
#include "modules/devices/update_operation.service.h"
#include "modules/identity/identity.service.h"
#include "modules/sessions/session.service.h"
#include "modules/telegram/telegram.service.h"
#include "modules/tokens/token.service.h"
#include "server.config.h"

namespace ultraterimal::server {
// Accessed only on the owning Worker, including during shutdown. Remote
// teardown holds a weak reference so it cannot extend Worker state lifetime.
struct LiveConnections {
    std::unordered_map<std::string, std::shared_ptr<ControlConnection>> controlConnections;
    std::unordered_map<std::string, std::shared_ptr<DesktopSession>> desktopSessions;
    std::unordered_map<std::string, std::shared_ptr<TerminalSession>> terminalSessions;
};
struct ConnectionOwner {
    ruvia::worker_ref worker;
    std::weak_ptr<LiveConnections> live;
};
struct ServerSharedState {
    std::shared_ptr<DesktopBudget> desktopBudget = std::make_shared<DesktopBudget>(256 * 1024 * 1024);
    std::atomic_bool telegramConfiguring{false};
    FileTransferHub fileTransfers;
    DesktopSnapshotHub desktopSnapshots{desktopBudget};
    StatusBroadcastState statusBroadcast;

    void bindWorkers();
    const ConnectionOwner& owner(ruvia::worker_id id) const { return owners_.at(id); }

  private:
    std::unordered_map<ruvia::worker_id, ConnectionOwner> owners_;
};
struct ServerRuntime {
    ServerConfig config;
    std::shared_ptr<ServerSharedState> shared;
    IdentityService identities;
    DeviceService devices;
    UpdateOperationService updates;
    SessionService sessions;
    TelegramService telegram;
    TokenService tokens;
    StatusHub status{shared->statusBroadcast};
    std::shared_ptr<LiveConnections> live = std::make_shared<LiveConnections>();

    explicit ServerRuntime(ServerConfig value, std::shared_ptr<ServerSharedState> sharedState = std::make_shared<ServerSharedState>())
        : config(std::move(value)),
          shared(std::move(sharedState)),
          identities(config.securityKey),
          sessions(config.securityKey),
          telegram(config.securityKey) {}
};
} // namespace ultraterimal::server
