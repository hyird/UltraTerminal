#include "terminal.controller.h"

#include "terminal_exchange.runtime.h"

namespace ultraterimal::server {
ruvia::task<void> TerminalController::terminal(ruvia::upgraded_context& context, ruvia::websocket& socket) {
    return runTerminalChannel(context, socket, context.state().get<UserIdentity>());
}
} // namespace ultraterimal::server
