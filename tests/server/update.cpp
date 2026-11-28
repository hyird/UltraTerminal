#include <array>
#include <blocking_pool.h>
#include <chrono>
#include <deque>
#include <event_loop.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <task.h>
#include <vector>

#include <openssl/evp.h>

#include "features/native/update.runtime.h"

namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

std::string sha256Hex(std::string_view data) {
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    require(ctx && EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) == 1 &&
                EVP_DigestUpdate(ctx.get(), data.data(), data.size()) == 1,
            "EVP digest init/update failed");
    std::array<unsigned char, 32> digest{};
    unsigned len = 0;
    require(EVP_DigestFinal_ex(ctx.get(), digest.data(), &len) == 1 && len == digest.size(), "EVP digest final failed");
    std::string hex;
    hex.reserve(64);
    for (unsigned char byte : digest) {
        hex.push_back("0123456789abcdef"[byte >> 4]);
        hex.push_back("0123456789abcdef"[byte & 15]);
    }
    return hex;
}

struct FakeFrame {
    std::string data;
    std::string_view payload() const noexcept { return data; }
};

struct FakeConnection {
    std::deque<FakeFrame> incoming;
    std::vector<std::string> outgoing;
    ruvia::task<std::optional<FakeFrame>> read(std::chrono::milliseconds = {}) {
        if (incoming.empty()) {
            co_return std::nullopt;
        }
        auto next = std::move(incoming.front());
        incoming.pop_front();
        co_return next;
    }
    ruvia::task<void> binary(std::string bytes) {
        outgoing.push_back(std::move(bytes));
        co_return;
    }
};

struct FakeContext {
    ruvia::worker_ref worker;
    ultraterimal::server::ServerRuntime runtime;
    ultraterimal::server::DeviceIdentity identity;
    template <typename T>
    T& worker_state() {
        return runtime;
    }
    template <typename T>
    const T& request_state() const {
        return identity;
    }
    template <typename Fn>
    auto run_blocking(Fn&& fn) {
        return ruvia::run_blocking(worker, std::forward<Fn>(fn));
    }
};

ruvia::task<void> exercise(ruvia::worker_ref worker, std::filesystem::path releaseDir) {
    using namespace ultraterimal;
    server::ServerConfig cfg;
    cfg.agentReleaseDir = releaseDir;
    cfg.securityKey = std::string(64, 'k');
    FakeContext ctx{worker, server::ServerRuntime(cfg), {"d-1111111111111111111111111111111111111111111111111111111111111111", {}}};

    const std::string winPayload(protocol::kUpdateChunkBytes + 512, 'W');
    const std::string winSha = sha256Hex(winPayload);
    wire::AgentUpdate winUpdate;
    winUpdate.set_version("1.0.70");
    winUpdate.set_sha256(winSha);
    winUpdate.set_size(winPayload.size());

    // 1. Valid multi-chunk Windows update stream + ack read.
    {
        FakeConnection conn;
        conn.incoming.push_back({winUpdate.SerializeAsString()});
        conn.incoming.push_back({"verified"});
        co_await server::serveAgentUpdateWithPlatform(ctx, conn, [](const std::string&) -> ruvia::task<std::optional<std::string>> {
            co_return std::string("windows-x64");
        });
        require(conn.outgoing.size() == 2, "Expected 2 chunks for Windows package");
        std::string reassembled;
        std::uint64_t offset = 0;
        for (const auto& raw : conn.outgoing) {
            wire::AgentUpdateChunk chunk;
            require(chunk.ParseFromString(raw), "Malformed chunk protobuf");
            require(protocol::validUpdateChunk(chunk, offset, winPayload.size()), "Invalid chunk metadata");
            reassembled += chunk.data();
            offset += chunk.data().size();
        }
        require(reassembled == winPayload, "Reassembled Windows package mismatch");
        require(conn.incoming.empty(), "Final ack was not read");
    }

    // 2. Digest/version mismatch must return early without sending chunks.
    {
        FakeConnection conn;
        wire::AgentUpdate bad = winUpdate;
        bad.set_version("9.9.9");
        conn.incoming.push_back({bad.SerializeAsString()});
        co_await server::serveAgentUpdateWithPlatform(ctx, conn, [](const std::string&) -> ruvia::task<std::optional<std::string>> {
            co_return std::string("windows-x64");
        });
        require(conn.outgoing.empty(), "Mismatched version sent chunks");
    }

    // 3. Missing platform must return early without sending chunks.
    {
        FakeConnection conn;
        conn.incoming.push_back({winUpdate.SerializeAsString()});
        co_await server::serveAgentUpdateWithPlatform(ctx, conn, [](const std::string&) -> ruvia::task<std::optional<std::string>> {
            co_return std::nullopt;
        });
        require(conn.outgoing.empty(), "Missing platform sent chunks");
    }
}
} // namespace

int main() {
    using namespace ultraterimal;
    const auto tempDir = std::filesystem::temp_directory_path() / "ultraterimal-server-update-test";
    std::filesystem::remove_all(tempDir);
    std::filesystem::create_directories(tempDir / "assets");
    try {
        const std::string winPayload(protocol::kUpdateChunkBytes + 512, 'W');
        {
            std::ofstream bin(tempDir / "assets" / "ultraterimal-agent-1.0.70.msi", std::ios::binary);
            bin.write(winPayload.data(), static_cast<std::streamsize>(winPayload.size()));
            std::ofstream manifest(tempDir / "windows-agent.json", std::ios::binary);
            manifest << "{\"file\":\"/assets/ultraterimal-agent-1.0.70.msi\",\"version\":\"1.0.70\",\"sha256\":\"" << sha256Hex(winPayload) << "\"}";
        }
        ruvia::blocking_pool bp{{.thread_count_ = 1, .queue_capacity_ = 8}};
        ruvia::event_loop_pool pool({.loop_count_ = 1, .blocking_pool_ = &bp});
        pool.start();
        const auto loop = pool.loop(0);
        auto task = loop.submit(exercise(loop.worker(), tempDir)).take_value();
        std::move(task).take_value();
        pool.join();
        std::filesystem::remove_all(tempDir);
        std::cout << "Server update streaming and validation tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::filesystem::remove_all(tempDir);
        std::cerr << error.what() << '\n';
        return 1;
    }
}
