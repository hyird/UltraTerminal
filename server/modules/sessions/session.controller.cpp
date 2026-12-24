#include "session.controller.h"

#include "features/control/device_dispatch.runtime.h"
#include "features/sessions/session_dispatch.runtime.h"

namespace ultraterimal::server {
ruvia::task<ruvia::http_response> SessionController::create(ruvia::context& context, const SessionCreateRequest& body) {
    SessionRequest request;
    request.verificationCode = optionalTextValue(body.get<"verification_code">());
    request.reconnectSessionId = optionalTextValue(body.get<"reconnect_session_id">());
    request.userId = context.state().get<UserIdentity>().id;
    request.loginHash = context.state().get<UserIdentity>().loginHash;
    if (const auto& approvalId = body.get<"approval_id">()) {
        request.approvalId = textValue(*approvalId);
    }
    request.deviceId = textValue(body.get<"device_id">());
    const auto kind = body.get<"kind">().view();
    request.kind = kind == "desktop" ? wire::DESKTOP : kind == "ssh" ? wire::SSH
                                                                     : wire::SESSION_UNSPECIFIED;
    request.writeControl = body.get<"write_control">();
    request.preempt = body.get<"preempt">();
    if (request.kind == wire::SESSION_UNSPECIFIED) {
        co_return context.error_response({.status_ = ruvia::http_status::bad_request, .code_ = "invalid_kind", .message_ = "Unsupported session kind"});
    }
    const auto contract = body.get<"desktop_input_contract">();
    if (request.kind == wire::DESKTOP && request.writeControl) {
        if (!contract || *contract != 2) {
            co_return context.error_response({.status_ = ruvia::http_status::bad_request, .code_ = "desktop_input_upgrade_required", .message_ = "Writable desktop requires the input generation contract"});
        }
        request.desktopInputContract = 2;
    } else if (contract) {
        co_return context.error_response({.status_ = ruvia::http_status::bad_request, .code_ = "invalid_field", .message_ = "Input contract only applies to writable desktop sessions"});
    }
    auto& runtime = context.worker_state<ServerRuntime>();
    const auto caps = co_await queryDeviceSessionCapabilities(context.worker(), runtime, request.deviceId, request.kind, request.desktopInputContract);
    if (!caps) {
        co_return context.error_response({.status_ = ruvia::http_status::service_unavailable, .code_ = "dispatch_failed", .message_ = "Agent status is unavailable"});
    }
    request.agentInputContractSupported = caps->inputSupported;
    request.agentRequestedSupported = caps->requestedSupported;
    const auto db = ruvia::db(context);
    // Authorize before exposing online/capability state or dispatching to the device.
    const auto issued = co_await runtime.sessions.create(db, request);
    if (!issued) {
        if (issued.error() == SessionFailure::kUnavailable) {
            co_return context.error_response({.status_ = ruvia::http_status::conflict, .code_ = "device_unavailable", .message_ = "Device capability or control connection unavailable"});
        }
        if (issued.error() == SessionFailure::kVerificationRequired || issued.error() == SessionFailure::kVerificationFailed) {
            co_return context.error_response({.status_ = ruvia::http_status::forbidden, .code_ = issued.error() == SessionFailure::kVerificationRequired ? "connection_verification_required" : "connection_verification_failed", .message_ = "Authenticator verification required"});
        }
        if (issued.error() == SessionFailure::kApprovalRequired) {
            co_return context.error_response({.status_ = ruvia::http_status::conflict, .code_ = "approval_required", .message_ = "Requester Telegram verification required"});
        }
        const auto status = issued.error() == SessionFailure::kDenied ? ruvia::http_status::forbidden : issued.error() == SessionFailure::kInvalid ? ruvia::http_status::bad_request
                                                                                                                                                   : ruvia::http_status::conflict;
        co_return context.error_response({.status_ = status, .code_ = issued.error() == SessionFailure::kIncompatible ? "desktop_input_upgrade_required" : "session_rejected", .message_ = "Session request rejected"});
    }
    for (const auto& sessionId : issued->preemptedSessions) {
        closeDesktopSession(runtime, sessionId, DesktopCloseReason::kPreempted);
    }
    wire::Envelope command;
    command.set_session_id(issued->id);
    auto* open = command.mutable_session_open();
    open->set_kind(request.kind);
    open->set_write_control(request.writeControl);
    open->set_desktop_input_contract(request.desktopInputContract);
    SessionCreateResponse response;
    response.set<"id">(issued->id).set<"state">("pending").set<"expires_in">(60);
    auto& channels = response.ensure<"channels">();
    for (const auto& channel : issued->channels) {
        auto* grant = open->add_channels();
        grant->set_channel_id(channel.id);
        grant->set_purpose(channel.purpose);
        grant->set_ticket(channel.agentTicket);
        SessionChannelItem item;
        item.set<"id">(channel.id).set<"purpose">(static_cast<std::int32_t>(channel.purpose)).set<"ticket">(channel.browserTicket);
        channels.push_back(std::move(item));
    }
    const auto dispatched = co_await dispatchSessionOpen(context.worker(), runtime, request.deviceId, std::move(command), issued->preemptedSessions);
    if (!dispatched) {
        for (const auto& sessionId : issued->preemptedSessions) {
            sendDeviceSessionClose(runtime, request.deviceId, sessionId, "preempted");
        }
        if (dispatched.error() == DispatchError::kInterrupted) {
            sendDeviceSessionClose(runtime, request.deviceId, issued->id, "open_interrupted");
        }
        (void)co_await runtime.sessions.close(db, request.userId, issued->id, SessionEnd::kFailure);
        if (dispatched.error() != DispatchError::kUnavailable) {
            co_return context.error_response({.status_ = ruvia::http_status::service_unavailable, .code_ = "dispatch_failed", .message_ = "Device session handoff failed"});
        }
        co_return context.error_response({.status_ = ruvia::http_status::conflict, .code_ = "device_unavailable", .message_ = "Device capability or control connection unavailable"});
    }
    co_return jsonResponse(context, response, {.status_ = ruvia::http_status::accepted});
}
ruvia::task<ruvia::http_response> SessionController::get(ruvia::context& context) {
    const auto info = co_await context.worker_state<ServerRuntime>().sessions.get(ruvia::db(context), context.state().get<UserIdentity>().id, std::string(context.request().param("id").value_or("")));
    if (!info) {
        co_return context.error_response({.status_ = ruvia::http_status::not_found, .code_ = "not_found", .message_ = "Session not found"});
    }
    SessionInfoResponse response;
    response.set<"id">(info->id).set<"device_id">(info->deviceId).set<"state">(info->state).set<"end_reason">(info->endReason);
    co_return jsonResponse(context, response);
}
ruvia::task<ruvia::http_response> SessionController::close(ruvia::context& context) {
    auto& runtime = context.worker_state<ServerRuntime>();
    const auto db = ruvia::db(context);
    const auto& user = context.state().get<UserIdentity>().id;
    const auto session = std::string(context.request().param("id").value_or(""));
    const auto info = co_await runtime.sessions.get(db, user, session);
    if (!info) {
        co_return context.error_response({.status_ = ruvia::http_status::not_found, .code_ = "not_found", .message_ = "Session not found"});
    }
    (void)co_await runtime.sessions.close(db, user, session, SessionEnd::kUser);
    if (info->state != "closed") {
        closeDesktopSession(runtime, info->id, DesktopCloseReason::kUserClosed);
        closeTerminalSession(runtime, info->id, TerminalCloseReason::kUserClosed);
        sendDeviceSessionClose(runtime, info->deviceId, info->id, "user_closed");
    }
    SessionCloseResponse response;
    response.set<"id">(info->id).set<"state">("closed");
    co_return jsonResponse(context, response);
}
} // namespace ultraterimal::server
