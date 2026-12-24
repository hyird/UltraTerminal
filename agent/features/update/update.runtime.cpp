#include "update.runtime.h"

#include <asio/co_spawn.hpp>
#include <chrono>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <system_error>
#include <utility>

#include <ruvia/asio_bridge.h>
#include <ruvia/blocking_pool.h>
#include <ruvia/worker_timer.h>

#include "config/version.config.h"
#include "features/connection/connection.transport.h"
#include "features/connection/deadline.runtime.h"
#include "platform/platform.transport.h"
#include "platform/update_journal.transport.h"
#include "platform/update_package.transport.h"

namespace ultraterimal::agent {
namespace {
// This coroutine owns its inputs. No coroutine borrows a factory closure or
// the command at the front of the control mailbox across a suspension.
asio::awaitable<void> download(ruvia::event_loop_ref loop, ConnectionConfig config, std::filesystem::path directory, std::shared_ptr<const wire::Envelope> command, ruvia::stop_token stop) {
    const auto& update = command->agent_update();
    auto load = ruvia::run_blocking_joined(loop.worker(), [file = config.credentialFile] { return loadCredential(file); }, {.stop_token_ = stop});
    auto credential = (co_await ruvia::as_awaitable(std::move(load))).take_value();
    auto transport = std::make_shared<DeviceTransport>(loop, config, protocol::kMaximumControlBytes, wire::NativeConnect::AGENT_UPDATE);
    auto cancel = stop.register_callback([transport, loop]() noexcept {
        if (loop.worker().is_current()) {
            transport->cancel();
        } else {
            (void)loop.defer_cleanup([transport] { transport->cancel(); });
        }
    });
    ScopedDeadline deadline;
    deadline.arm(std::chrono::minutes(15), [transport] { transport->cancel(); });
    co_await transport->connect(std::move(credential));
    co_await transport->send(update.SerializeAsString());
    auto open = ruvia::run_blocking_joined(loop.worker(), [directory = std::move(directory), command] { return std::make_shared<UpdatePackageWriter>(directory, command->agent_update()); }, {.stop_token_ = stop});
    auto package = (co_await ruvia::as_awaitable(std::move(open))).take_value();
    while (package->bytesWritten() < update.size()) {
        auto chunk = protocol::parseBoundedProto<wire::AgentUpdateChunk>(co_await transport->receive(), protocol::kUpdateChunkBytes + 64);
        if (!chunk) {
            throw std::runtime_error("Malformed update chunk");
        }
        auto write = ruvia::run_blocking_joined(loop.worker(), [package, chunk = std::move(*chunk)] { package->write(chunk); }, {.stop_token_ = stop});
        (co_await ruvia::as_awaitable(std::move(write))).take_value();
    }
    auto publish = ruvia::run_blocking_joined(loop.worker(), [package = std::move(package)] { package->commit(); }, {.stop_token_ = stop});
    (co_await ruvia::as_awaitable(std::move(publish))).take_value();
    co_await transport->send("verified");
    try {
        co_await transport->close();
    } catch (const std::exception&) {
        // The authenticated transfer and its acknowledgement have completed.
        transport->cancel();
    }
}

void handoff(const std::filesystem::path& executable, const wire::AgentUpdate& update, bool verified, const ruvia::stop_token& stop) {
    UpdateJournal journal(executable.parent_path() / ".update");
    const auto reserved = journal.launchRequest();
    if (!reserved || reserved->operation_id() != update.operation_id()) {
        return;
    }
    if (verified && !stop.stop_requested() && reserved->sha256() == update.sha256() && reserved->size() == update.size() && reserved->version() == update.version()) {
        try {
            if (launchAgentUpdate(executable, update)) {
                return; // Only the independent installer may publish the result now.
            }
        } catch (const std::exception&) {
            // A launch error is terminal. Never try launching a second installer.
        }
    }
    journal.finish(update.operation_id(), verified ? 1 : 13);
}
} // namespace

ruvia::task<void> prepareAgentUpdate(ruvia::event_loop_ref loop, const ConnectionConfig& config, const std::filesystem::path& executable, std::shared_ptr<const wire::Envelope> command, ruvia::stop_token stop) {
    bool verified = false;
    if (!stop.stop_requested()) {
        try {
            const auto result = co_await ruvia::async_asio(loop.worker(), [&](auto done) {
                asio::co_spawn(ruvia::asio_executor(loop), download(loop, config, executable.parent_path() / ".update", command, stop), [done = std::move(done)](std::exception_ptr error) mutable {
                    done(error ? std::make_error_code(std::errc::io_error) : std::error_code{});
                });
            });
            verified = result.ok();
        } catch (const std::exception&) {
            // Even an initiation failure must settle the durable reservation.
        }
    }
    // A disconnect cancels I/O, not the obligation to persist its outcome.
    // Only queue_full means no work ran and it is safe to submit again.
    for (;;) {
        auto work = ruvia::run_blocking_joined(loop.worker(), [path = executable, command, verified, stop] { handoff(path, command->agent_update(), verified, stop); });
        auto outcome = co_await std::move(work);
        if (outcome.status() != ruvia::blocking_status::queue_full) {
            std::move(outcome).take_value();
            co_return;
        }
        if (co_await ruvia::sleep_for(loop.worker(), std::chrono::milliseconds(100)) != ruvia::sleep_status::elapsed) {
            co_return;
        }
    }
}

int runAgentUpdate() {
    try {
        PlatformAgentUpdate installer;
        UpdateJournal journal(installer.directory());
        const auto request = journal.launchRequest();
        if (!request) {
            return 1;
        }
        std::uint32_t result = 13;
        if (protocol::newerUpdate(*request, kAgentVersion)) {
            try {
                result = installer.install(*request);
            } catch (const std::exception&) {
                result = 1;
            }
        }
        journal.finish(request->operation_id(), result);
        return result == 0 || result == 3010 ? 0 : 1;
    } catch (const std::exception&) {
        std::cerr << "Cannot acquire update reservation or persist installer result\n";
        return 1;
    }
}
} // namespace ultraterimal::agent
