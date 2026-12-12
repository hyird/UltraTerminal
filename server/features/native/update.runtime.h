#pragma once
#include <chrono>
#include <fstream>
#include <memory>
#include <string>

#include <ruvia/task.h>

#include "common/database.h"
#include "common/log.h"
#include "config/server.runtime.h"
#include "modules/devices/update.service.h"

namespace ultraterimal::server {
template <typename Context, typename Connection, typename PlatformLookup>
ruvia::task<void> serveAgentUpdateWithPlatform(Context& context, Connection& socket, const std::string& deviceId, PlatformLookup&& lookupPlatform) {
    const auto first = co_await socket.read(std::chrono::seconds(15));
    const auto parsed = protocol::parseBoundedProto<wire::AgentUpdate>(first ? first->text() : std::string_view{}, 1024, true);
    if (!first || !parsed || !protocol::validUpdate(*parsed)) {
        log::warn("agent_update_rejected reason=invalid_request present={} bytes={}", static_cast<bool>(first), first ? first->text().size() : 0);
        co_return;
    }
    const auto& requested = *parsed;
    auto& runtime = context.template worker_state<ServerRuntime>();
    const auto platform = co_await lookupPlatform(deviceId);
    if (!platform) {
        log::warn("agent_update_rejected device_id={} reason=platform_missing version={}", deviceId, requested.version());
        co_return;
    }
    auto releaseResult = co_await context.run_blocking([root = runtime.config.agentReleaseDir, platform = *platform] { return agentRelease(root, platform); });
    const auto release = releaseResult.completed() ? std::move(releaseResult).take_value() : std::nullopt;
    if (!release || release->update.version() != requested.version() || release->update.sha256() != requested.sha256() || release->update.size() != requested.size()) {
        log::warn("agent_update_rejected device_id={} platform={} reason=release_mismatch requested_version={} requested_size={} release_present={} release_version={}",
                  deviceId, *platform, requested.version(), requested.size(), release.has_value(), release ? release->update.version() : std::string{});
        co_return;
    }
    auto fileResult = co_await context.run_blocking([path = release->file] { return std::make_shared<std::ifstream>(path, std::ios::binary); });
    if (!fileResult.completed()) {
        log::warn("agent_update_rejected device_id={} reason=open_failed version={}", deviceId, requested.version());
        co_return;
    }
    auto file = std::move(fileResult).take_value();
    if (!*file) {
        log::warn("agent_update_rejected device_id={} reason=file_unreadable version={}", deviceId, requested.version());
        co_return;
    }
    log::info("agent_update_serving device_id={} platform={} version={} size={}", deviceId, *platform, requested.version(), requested.size());
    std::uint64_t offset = 0;
    while (offset < requested.size()) {
        auto dataResult = co_await context.run_blocking([file, count = std::min<std::uint64_t>(protocol::kUpdateChunkBytes, requested.size() - offset)] {
            std::string bytes;
            bool ok = true;
            bytes.resize_and_overwrite(static_cast<std::size_t>(count), [&](char* dst, std::size_t n) {
                file->read(dst, static_cast<std::streamsize>(n));
                if (static_cast<std::size_t>(file->gcount()) != n) {
                    ok = false;
                    return std::size_t{0};
                }
                return n;
            });
            if (!ok) {
                throw std::runtime_error("Update package truncated");
            }
            return bytes;
        });
        if (!dataResult.completed()) {
            log::warn("agent_update_aborted device_id={} reason=read_failed version={} offset={}", deviceId, requested.version(), offset);
            co_return;
        }
        auto data = std::move(dataResult).take_value();
        wire::AgentUpdateChunk chunk;
        chunk.set_offset(offset);
        offset += data.size();
        chunk.set_data(std::move(data));
        co_await socket.binary(chunk.SerializeAsString());
    }
    log::info("agent_update_sent device_id={} version={} size={}", deviceId, requested.version(), requested.size());
    // Client verifies the complete package before acknowledging; keep the last write alive.
    (void)co_await socket.read(std::chrono::seconds(30));
}

template <typename Context, typename Connection>
ruvia::task<void> serveAgentUpdate(Context& context, Connection& socket, const std::string& deviceId) {
    auto& runtime = context.template worker_state<ServerRuntime>();
    const auto db = ruvia::db(context);
    co_await serveAgentUpdateWithPlatform(context, socket, deviceId, [&runtime, db](const std::string& id) {
        return runtime.devices.platform(db, id);
    });
}
} // namespace ultraterimal::server
