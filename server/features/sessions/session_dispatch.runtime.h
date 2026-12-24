#pragma once

#include <string>

#include "features/desktop/desktop.runtime.h"
#include "features/terminal/terminal.runtime.h"

namespace ultraterimal::server {
struct ServerRuntime;
void closeDesktopSession(ServerRuntime& local, const std::string& sessionId, DesktopCloseReason reason, DesktopCloseOrigin origin = DesktopCloseOrigin::kServer);
void closeTerminalSession(ServerRuntime& local, const std::string& sessionId, TerminalCloseReason reason = TerminalCloseReason::kServerStopped);
} // namespace ultraterimal::server
