#include "desktop.controller.h"

#include "desktop_exchange.runtime.h"

namespace ultraterimal::server {
ruvia::task<void> DesktopController::control(ruvia::upgraded_context& context, ruvia::websocket& socket) {
    return runDesktopChannel(context, socket, context.state().get<UserIdentity>(), wire::DESKTOP_INPUT);
}
ruvia::task<void> DesktopController::video(ruvia::upgraded_context& context, ruvia::websocket& socket) {
    return runDesktopChannel(context, socket, context.state().get<UserIdentity>(), wire::DESKTOP_VIDEO);
}
} // namespace ultraterimal::server
