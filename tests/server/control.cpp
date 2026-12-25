#include <chrono>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <utility>

#include <ruvia/task_group.h>
#include <ruvia/worker_pool.h>

#include "features/control/control.runtime.h"

namespace {
ruvia::task<void> replyLogin(ultraterimal::server::ControlConnection& connection, bool disconnect) {
    auto bytes = co_await connection.receive({});
    if (!bytes) {
        throw std::runtime_error("Missing Windows credential request");
    }
    const auto request = ultraterimal::protocol::decodeMessage(*bytes);
    if (!request || !request->has_windows_login_request()) {
        throw std::runtime_error("Wrong Windows credential request");
    }
    if (disconnect) {
        connection.close();
    } else {
        ultraterimal::wire::WindowsLoginResult result;
        result.set_request_id(request->windows_login_request().request_id());
        result.set_success(true);
        if (!connection.windowsLoginReply(result)) {
            throw std::runtime_error("Valid Windows credential reply rejected");
        }
    }
}
ruvia::task<void> replyRestartLate(ultraterimal::server::ControlConnection& connection, ruvia::worker_ref worker, bool& accepted) {
    auto bytes = co_await connection.receive({});
    if (!bytes) {
        throw std::runtime_error("Missing restart request for timeout test");
    }
    const auto request = ultraterimal::protocol::decodeMessage(*bytes);
    if (!request || !request->has_windows_restart_request()) {
        throw std::runtime_error("Wrong restart request for timeout test");
    }
    (void)co_await ruvia::sleep_for(worker, std::chrono::seconds(6));
    ultraterimal::wire::WindowsRestartResult late;
    late.set_operation_id(request->windows_restart_request().operation_id());
    late.set_status(ultraterimal::wire::WindowsRestartResult::ACCEPTED);
    accepted = connection.windowsRestartReply(late);
    late.set_operation_id("not-a-sent-operation");
    if (connection.windowsRestartReply(late)) {
        throw std::runtime_error("Unknown restart operation was accepted");
    }
}
ruvia::task<void> replyExec(ultraterimal::server::ControlConnection& connection) {
    const auto raw = co_await connection.receive({});
    if (!raw.has_value()) {
        throw std::runtime_error("Missing exec command request");
    }
    const auto env = ultraterimal::protocol::decodeMessage(*raw);
    if (!env || !env->has_exec_command_request()) {
        throw std::runtime_error("Wrong exec command request");
    }
    ultraterimal::wire::ExecCommandResult res;
    res.set_request_id(env->exec_command_request().request_id());
    res.set_success(true);
    res.set_stdout_data("hi");
    if (!connection.execCommandReply(res)) {
        throw std::runtime_error("Valid exec command reply rejected");
    }
}
ruvia::task<void> replyDesktopAction(ultraterimal::server::ControlConnection& connection) {
    const auto raw = co_await connection.receive({});
    if (!raw.has_value()) {
        throw std::runtime_error("Missing desktop action request");
    }
    const auto env = ultraterimal::protocol::decodeMessage(*raw);
    if (!env || !env->has_desktop_action_request()) {
        throw std::runtime_error("Wrong desktop action request");
    }
    ultraterimal::wire::DesktopActionResult res;
    res.set_request_id(env->desktop_action_request().request_id());
    res.set_success(true);
    res.set_display_width(1920);
    res.set_display_height(1080);
    if (!connection.desktopActionReply(res)) {
        throw std::runtime_error("Valid desktop action reply rejected");
    }
}
void require(bool value) {
    if (!value) {
        throw std::runtime_error("Control queue invariant failed");
    }
}
ruvia::task<void> exercise(ruvia::worker_ref worker) {
    using namespace ultraterimal;
    server::ControlConnection connection(worker);
    wire::Envelope heartbeat;
    heartbeat.mutable_heartbeat();
    require(!connection.enqueue(heartbeat));
    connection.ready = true;
    for (int i = 0; i < 32; ++i) {
        require(connection.enqueue(heartbeat));
    }
    require(!connection.enqueue(heartbeat));
    auto bytes = co_await connection.receive({});
    require(bytes.has_value());
    const auto first = protocol::decodeMessage(*bytes);
    require(first && first->sequence() == 2);
    require(connection.enqueue(heartbeat));
    for (std::uint64_t sequence = 3; sequence <= 34; ++sequence) {
        bytes = co_await connection.receive({});
        const auto message = bytes ? protocol::decodeMessage(*bytes) : tl::unexpected(protocol::MessageError::kInvalidField);
        require(message && message->sequence() == sequence);
    }
    wire::Envelope open;
    open.set_session_id("session");
    auto* session = open.mutable_session_open();
    session->set_kind(wire::DESKTOP);
    for (auto purpose : {wire::DESKTOP_INPUT, wire::DESKTOP_VIDEO}) {
        auto* grant = session->add_channels();
        grant->set_channel_id(purpose == wire::DESKTOP_INPUT ? "input" : "video");
        grant->set_purpose(purpose);
        grant->set_ticket(std::string(4096, 't'));
    }
    int accepted = 0;
    while (connection.enqueue(open)) {
        require(++accepted <= 32);
    }
    require(accepted > 0 && accepted < 32); // Byte bound must reject before the count bound.
    for (int i = 0; i < accepted; ++i) {
        require((co_await connection.receive({})).has_value());
    }
    ruvia::stop_source stop;
    wire::WindowsLoginRequest login;
    login.set_action(wire::WindowsLoginRequest::READ);
    wire::WindowsRestartRequest restart;
    restart.set_operation_id(std::string(64, 'a'));
    restart.set_device_id("d-" + std::string(64, 'b'));
    restart.set_expires_at_unix_seconds(1);
    require(!connection.enqueueRestart(restart)); // Old Agent capability: definitely not queued.
    connection.capabilities.set_system_restart(true);
    require(connection.enqueueRestart(restart));
    auto restartBytes = co_await connection.receive({});
    require(restartBytes.has_value());
    const auto restartMessage = protocol::decodeMessage(*restartBytes);
    require(restartMessage && restartMessage->has_windows_restart_request());
    wire::WindowsRestartResult restartResult;
    restartResult.set_operation_id(restart.operation_id());
    restartResult.set_status(wire::WindowsRestartResult::ACCEPTED);
    require(connection.windowsRestartReply(restartResult));
    require(connection.windowsRestartReply(restartResult)); // Repeated known response remains correlated.
    // More than 128 restart operations on a long-lived control connection evict oldest history instead of locking out.
    for (int i = 0; i < 130; ++i) {
        wire::WindowsRestartRequest batch;
        std::string id(64, '0');
        id[61] = static_cast<char>('0' + (i / 100) % 10);
        id[62] = static_cast<char>('0' + (i / 10) % 10);
        id[63] = static_cast<char>('0' + (i % 10));
        batch.set_operation_id(id);
        batch.set_device_id(restart.device_id());
        batch.set_expires_at_unix_seconds(1);
        require(connection.enqueueRestart(batch));
        require((co_await connection.receive({})).has_value());
    }
    require(connection.restartOperations().size() == 128);
    require(!connection.windowsRestartReply(restartResult)); // Oldest entry was evicted.
    wire::WindowsRestartResult unknownRestart;
    unknownRestart.set_operation_id("not-a-sent-operation");
    unknownRestart.set_status(wire::WindowsRestartResult::ACCEPTED);
    require(!connection.windowsRestartReply(unknownRestart));
    restart.set_operation_id(std::string(64, 'c'));
    bool lateAccepted = false;
    {
        const auto lateRepliesWorker = worker;
        ruvia::task_group lateReplies(lateRepliesWorker);
        bool lateRepliesJoined = false;
        std::exception_ptr lateRepliesFailure;
        try {
            // enqueue is synchronous; an arbitrarily late ACK remains independently routable.
            require(connection.enqueueRestart(restart));
            lateReplies.spawn(replyRestartLate(connection, worker, lateAccepted));
            lateRepliesJoined = true;
            co_await lateReplies.join();
            require(lateAccepted);
            for (int i = 0; i < 32; ++i) {
                require(connection.enqueue(heartbeat));
            }
            restart.set_operation_id(std::string(64, 'd'));
            require(!connection.enqueueRestart(restart)); // A full queue is a definite local rejection.
            unknownRestart.set_operation_id(restart.operation_id());
            require(!connection.windowsRestartReply(unknownRestart));
            for (int i = 0; i < 32; ++i) {
                require((co_await connection.receive({})).has_value());
            }
            require(!(co_await connection.windowsLogin(login))); // Old Agent capability.
            connection.capabilities.set_windows_login_settings(true);
            require(!(co_await connection.windowsLogin(login))); // No reply: bounded timeout.
            auto expired = protocol::decodeMessage(*(co_await connection.receive({})));
            require(expired && expired->has_windows_login_request());
            wire::WindowsLoginResult late;
            late.set_request_id(expired->windows_login_request().request_id());
            require(connection.windowsLoginReply(late));
            late.set_request_id(late.request_id() + 1);
            require(!connection.windowsLoginReply(late)); // Unsolicited future correlation.
            {
                const auto repliesWorker = worker;
                ruvia::task_group replies(repliesWorker);
                bool repliesJoined = false;
                std::exception_ptr repliesFailure;
                try {
                    replies.spawn(replyLogin(connection, false));
                    auto settings = co_await connection.windowsLogin(login);
                    require(settings && settings->success());
                    repliesJoined = true;
                    co_await replies.join();
                    connection.capabilities.set_exec_command(true);
                    connection.capabilities.set_desktop_automation(true);
                    wire::ExecCommandRequest execReq;
                    execReq.set_command("echo hi");
                    {
                        ruvia::task_group execScope(worker);
                        bool execJoined = false;
                        std::exception_ptr execFailure;
                        try {
                            execScope.spawn(replyExec(connection));
                            const auto execRes = co_await connection.execCommand(execReq);
                            require(execRes && execRes->success() && execRes->stdout_data() == "hi");
                            execJoined = true;
                            co_await execScope.join();
                        } catch (...) {
                            execFailure = std::current_exception();
                        }
                        if (!execJoined) {
                            execScope.request_stop();
                            try {
                                co_await execScope.join();
                            } catch (...) {
                                if (!execFailure) {
                                    execFailure = std::current_exception();
                                }
                            }
                        }
                        if (execFailure) {
                            std::rethrow_exception(execFailure);
                        }
                    }
                    wire::DesktopActionRequest actionReq;
                    actionReq.set_action(wire::DesktopActionRequest::ACTION_CLICK);
                    actionReq.set_normalized(true);
                    actionReq.set_x(100);
                    actionReq.set_y(200);
                    {
                        ruvia::task_group actionScope(worker);
                        bool actionJoined = false;
                        std::exception_ptr actionFailure;
                        try {
                            actionScope.spawn(replyDesktopAction(connection));
                            const auto actionRes = co_await connection.desktopAction(actionReq);
                            require(actionRes && actionRes->success() && actionRes->display_width() == 1920);
                            actionJoined = true;
                            co_await actionScope.join();
                        } catch (...) {
                            actionFailure = std::current_exception();
                        }
                        if (!actionJoined) {
                            actionScope.request_stop();
                            try {
                                co_await actionScope.join();
                            } catch (...) {
                                if (!actionFailure) {
                                    actionFailure = std::current_exception();
                                }
                            }
                        }
                        if (actionFailure) {
                            std::rethrow_exception(actionFailure);
                        }
                    }
                    {
                        const auto disconnectReplyWorker = worker;
                        ruvia::task_group disconnectReply(disconnectReplyWorker);
                        bool disconnectReplyJoined = false;
                        std::exception_ptr disconnectReplyFailure;
                        try {
                            disconnectReply.spawn(replyLogin(connection, true));
                            settings = co_await connection.windowsLogin(login);
                            require(settings && !settings->success()); // Disconnect wakes pending request.
                            disconnectReplyJoined = true;
                            co_await disconnectReply.join();
                            stop.request_stop();
                            require(!(co_await connection.receive(stop.token())));
                            connection.close();
                            require(!connection.enqueue(heartbeat));
                            require(!(co_await connection.receive({})));

                        } catch (...) {
                            disconnectReplyFailure = std::current_exception();
                        }
                        if (!disconnectReplyJoined) {
                            disconnectReply.request_stop();
                            try {
                                co_await disconnectReply.join();
                            } catch (...) {
                                if (!disconnectReplyFailure) {
                                    disconnectReplyFailure = std::current_exception();
                                }
                            }
                        }
                        if (disconnectReplyFailure) {
                            std::rethrow_exception(disconnectReplyFailure);
                        }
                    }

                } catch (...) {
                    repliesFailure = std::current_exception();
                }
                if (!repliesJoined) {
                    replies.request_stop();
                    try {
                        co_await replies.join();
                    } catch (...) {
                        if (!repliesFailure) {
                            repliesFailure = std::current_exception();
                        }
                    }
                }
                if (repliesFailure) {
                    std::rethrow_exception(repliesFailure);
                }
            }

        } catch (...) {
            lateRepliesFailure = std::current_exception();
        }
        if (!lateRepliesJoined) {
            lateReplies.request_stop();
            try {
                co_await lateReplies.join();
            } catch (...) {
                if (!lateRepliesFailure) {
                    lateRepliesFailure = std::current_exception();
                }
            }
        }
        if (lateRepliesFailure) {
            std::rethrow_exception(lateRepliesFailure);
        }
    }
}
ruvia::task<void> waitLoginCancelled(ultraterimal::server::ControlConnection& connection, ultraterimal::wire::WindowsLoginRequest login, bool& cancelled) {
    const auto result = co_await connection.windowsLogin(std::move(login));
    cancelled = result.has_value() && !result->success();
}
ruvia::task<void> callSupersede(ultraterimal::server::ControlConnection& connection, bool& ok) {
    ok = co_await connection.supersedeAndWait(std::chrono::seconds(5));
}
ruvia::task<void> exerciseSupersede(ruvia::worker_ref worker) {
    using namespace ultraterimal;
    server::ControlConnection connection(worker);
    connection.ready = true;
    connection.capabilities.set_windows_login_settings(true);
    bool aborted = false;
    connection.setAbortTransport([&] { aborted = true; });
    wire::WindowsLoginRequest login;
    login.set_action(wire::WindowsLoginRequest::READ);
    bool firstWaiterOk = false;
    bool secondWaiterOk = true;
    bool loginCancelled = false;
    ruvia::task_group group(worker);
    group.spawn(waitLoginCancelled(connection, login, loginCancelled));
    group.spawn(callSupersede(connection, firstWaiterOk));
    group.spawn(callSupersede(connection, secondWaiterOk));
    (void)co_await ruvia::sleep_for(worker, std::chrono::milliseconds(20));
    require(aborted && connection.superseded() && !connection.ready);
    connection.notifyRetired();
    co_await group.join();
    require(loginCancelled && firstWaiterOk && !secondWaiterOk);
    require(co_await connection.supersedeAndWait(std::chrono::seconds(1)));
}
ruvia::task<void> exerciseLegacy1080HelloAndUpdate(ruvia::worker_ref worker) {
    using namespace ultraterimal;
    // Simulate a 1.0.80 Agent Hello carrying removed/reserved Capabilities field 12 = 2.
    wire::Capabilities caps;
    caps.set_agent_update(true);
    std::string rawCaps = caps.SerializeAsString();
    rawCaps.push_back(static_cast<char>((12u << 3) | 0u)); // tag 12, varint
    rawCaps.push_back(static_cast<char>(2u));
    wire::Envelope hello;
    hello.set_protocol_version(protocol::kVersion);
    hello.set_sequence(1);
    hello.mutable_hello()->set_device_id("d-1080-upgrade");
    hello.mutable_hello()->set_agent_version("1.0.80");
    require(hello.mutable_hello()->mutable_capabilities()->ParseFromString(rawCaps));
    const auto encodedHello = protocol::encodeMessage(hello);
    require(encodedHello.has_value());
    const auto decodedHello = protocol::decodeMessage(*encodedHello);
    require(decodedHello && decodedHello->has_hello() && decodedHello->hello().agent_version() == "1.0.80" &&
            decodedHello->hello().capabilities().agent_update());

    server::ControlConnection connection(worker);
    connection.capabilities = decodedHello->hello().capabilities();
    connection.ready = true;
    const std::string opId(64, 'a');
    wire::Envelope updateCmd;
    auto* upd = updateCmd.mutable_agent_update();
    upd->set_operation_id(opId);
    upd->set_version("1.0.81");
    upd->set_sha256(std::string(64, 'b'));
    upd->set_size(4096);
    require(connection.enqueue(std::move(updateCmd)));
    const auto sentUpdate = co_await connection.receive({});
    require(sentUpdate.has_value());
    const auto decodedUpdate = protocol::decodeMessage(*sentUpdate);
    require(decodedUpdate && decodedUpdate->has_agent_update() && decodedUpdate->agent_update().operation_id() == opId);

    wire::Envelope result;
    result.set_protocol_version(protocol::kVersion);
    result.set_sequence(2);
    result.mutable_agent_update_result()->set_operation_id(opId);
    result.mutable_agent_update_result()->set_status(wire::AgentUpdateResult::COMPLETED);
    result.mutable_agent_update_result()->set_exit_code(0);
    const auto encodedResult = protocol::encodeMessage(result);
    require(encodedResult.has_value());
    const auto decodedResult = protocol::decodeMessage(*encodedResult);
    require(decodedResult && decodedResult->agent_update_result().operation_id() == opId);

    wire::Envelope ack;
    ack.mutable_agent_update_ack()->set_operation_id(opId);
    require(connection.enqueue(std::move(ack)));
    const auto sentAck = co_await connection.receive({});
    const auto decodedAck = sentAck ? protocol::decodeMessage(*sentAck) : tl::unexpected(protocol::MessageError::kMalformed);
    require(decodedAck && decodedAck->has_agent_update_ack() && decodedAck->agent_update_ack().operation_id() == opId);
}
} // namespace
int main() {
    try {
        ruvia::worker_pool pool({.loop_count_ = 1});
        pool.start();
        const auto loop = pool.loop(0);
        auto task = loop.submit(exercise(loop.worker())).take_value();
        std::move(task).take_value();
        auto supersedeTask = loop.submit(exerciseSupersede(loop.worker())).take_value();
        std::move(supersedeTask).take_value();
        auto legacyTask = loop.submit(exerciseLegacy1080HelloAndUpdate(loop.worker())).take_value();
        std::move(legacyTask).take_value();
        pool.join();
        std::cout << "Control readiness, queue count/bytes, FIFO sequencing, cancellation, supersede and close passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
