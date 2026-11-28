#pragma once
#include <chrono>
#include <memory>
#include <string>
#include <task.h>

#include "common/database.h"
#include "modules/devices/update.service.h"

namespace ultraterimal::server {
template <typename Context, typename Connection>
ruvia::task<void> serveAgentUpdate(Context& context, Connection& socket) {
    const auto first = co_await [&]() {
        if constexpr (requires { socket.read(std::chrono::seconds(15)); }) {
            return socket.read(std::chrono::seconds(15));
        } else {
            return socket.read();
        }
    }();
    const auto parsed = protocol::parseBoundedProto<wire::AgentUpdate>(first ? first->payload() : std::string_view{}, 1024, true);
    if (!first || !parsed || !protocol::validUpdate(*parsed)) {
        co_return;
    }
    const auto& requested = *parsed;
    const auto& deviceId = context.template request_state<DeviceIdentity>().id;
    auto& runtime = context.template worker_state<ServerRuntime>();
    const auto platform = co_await runtime.devices.platform(context.db(), deviceId);
    if (!platform) {
        co_return;
    }
    auto releaseResult = co_await context.run_blocking([root = runtime.config.agentReleaseDir, platform = *platform] { return agentRelease(root, platform); });
    const auto release = releaseResult.completed() ? std::move(releaseResult).take_value() : std::nullopt;
    if (!release || release->update.version() != requested.version() || release->update.sha256() != requested.sha256() || release->update.size() != requested.size()) {
        co_return;
    }
    auto fileResult = co_await context.run_blocking([path = release->file] { return std::make_shared<std::ifstream>(path, std::ios::binary); });
    if (!fileResult.completed()) {
        co_return;
    }
    auto file = std::move(fileResult).take_value();
    std::uint64_t offset = 0;
    while (offset < requested.size()) {
        auto dataResult = co_await context.run_blocking([file, count = std::min<std::uint64_t>(protocol::kUpdateChunkBytes, requested.size() - offset)] {
            std::string bytes(static_cast<std::size_t>(count), '\0');
            file->read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            if (static_cast<std::size_t>(file->gcount()) != bytes.size()) {
                throw std::runtime_error("Update package truncated");
            }
            return bytes;
        });
        if (!dataResult.completed()) {
            co_return;
        }
        auto data = std::move(dataResult).take_value();
        wire::AgentUpdateChunk chunk;
        chunk.set_offset(offset);
        offset += data.size();
        chunk.set_data(std::move(data));
        co_await socket.binary(chunk.SerializeAsString());
    }
    // Client verifies the complete package before acknowledging; keep the last write alive.
    if constexpr (requires { socket.read(std::chrono::seconds(30)); }) {
        (void)co_await socket.read(std::chrono::seconds(30));
    } else {
        (void)co_await socket.read();
    }
}
} // namespace ultraterimal::server
