#include "update.runtime.h"

#include <array>
#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>

#include <openssl/evp.h>
#include <ruvia/asio_bridge.h>
#include <ruvia/blocking_pool.h>
#include <ruvia/event_loop_ref.h>

#include "features/connection/connection.transport.h"
#include "features/connection/deadline.runtime.h"
#include "platform/platform.transport.h"
namespace ultraterimal::agent {
namespace {
// co_spawn starts this coroutine after the caller's temporary paths are destroyed.
asio::awaitable<void> download(ruvia::event_loop_ref loop, std::filesystem::path configPath, std::filesystem::path stagePath, wire::AgentUpdate update, std::string& stage) {
    stage = "load_config";
    auto config = loadConnectionConfig(configPath);
    auto transport = std::make_shared<DeviceTransport>(loop, config, protocol::kMaximumControlBytes, wire::NativeConnect::AGENT_UPDATE);
    ScopedDeadline deadline;
    deadline.arm(std::chrono::minutes(15), [transport] { transport->cancel(); });
    try {
        stage = "load_credential";
        const auto credential = loadCredential(config.credentialFile);
        stage = "connect";
        co_await transport->connect(credential);
        stage = "send_request";
        co_await transport->send(update.SerializeAsString());
        stage = "open_stage_file";
        std::ofstream file(stagePath, std::ios::binary | std::ios::trunc);
        std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> digest(EVP_MD_CTX_new(), EVP_MD_CTX_free);
        if (!file || !digest || EVP_DigestInit_ex(digest.get(), EVP_sha256(), nullptr) != 1) {
            throw std::runtime_error("Cannot stage package");
        }
        std::uint64_t offset = 0;
        while (offset < update.size()) {
            stage = "receive_chunk";
            const auto bytes = co_await transport->receive();
            wire::AgentUpdateChunk chunk;
            if (bytes.size() > protocol::kUpdateChunkBytes + 64 || !chunk.ParseFromArray(bytes.data(), static_cast<int>(bytes.size())) || !protocol::validUpdateChunk(chunk, offset, update.size())) {
                throw std::runtime_error("Invalid package chunk");
            }
            // This dedicated updater process performs no desktop or service work.
            stage = "write_stage_file";
            file.write(chunk.data().data(), static_cast<std::streamsize>(chunk.data().size()));
            if (!file || EVP_DigestUpdate(digest.get(), chunk.data().data(), chunk.data().size()) != 1) {
                throw std::runtime_error("Cannot stage package chunk");
            }
            offset += chunk.data().size();
        }
        stage = "verify_digest";
        file.close();
        std::array<unsigned char, 32> hash{};
        unsigned count = 0;
        if (!file || EVP_DigestFinal_ex(digest.get(), hash.data(), &count) != 1 || count != hash.size()) {
            throw std::runtime_error("Package digest failed");
        }
        std::string hex;
        for (auto byte : hash) {
            hex += "0123456789abcdef"[byte >> 4];
            hex += "0123456789abcdef"[byte & 15];
        }
        if (hex != update.sha256()) {
            throw std::runtime_error("Package digest mismatch");
        }
        stage = "send_ack";
        co_await transport->send("verified");
        deadline.disarm();
        stage = "close_transport";
        try {
            co_await transport->close();
        } catch (...) {
            // The package is already verified and acknowledged; proceed with installation.
            transport->cancel();
        }
    } catch (...) {
        deadline.disarm();
        transport->cancel();
        throw;
    }
}

} // namespace
int runAgentUpdate() {
    std::string stage = "init";
    std::optional<PlatformAgentUpdate> update;
    try {
        update.emplace();
        asio::io_context io;
        ruvia::event_loop_attachment attachment(io, {.blocking_pool_ = ruvia::blocking_pool_options{.thread_count_ = 1, .queue_capacity_ = 4}});
        std::exception_ptr failure;
        asio::co_spawn(ruvia::asio_executor(attachment.loop()), download(attachment.loop(), update->configPath(), update->stagePath(), update->request(), stage), [&](std::exception_ptr error) { failure = error; attachment.request_stop(); });
        attachment.run();
        if (failure) {
            std::rethrow_exception(failure);
        }
        stage = "install";
        return update->install();
    } catch (const std::exception& error) {
        std::cerr << "Agent update failed stage=" << stage << " detail=" << error.what() << "\n";
        try {
            const auto diagDir = update ? update->stagePath().parent_path() : agentExecutablePath().parent_path();
            std::ofstream diag(diagDir / "error.log", std::ios::binary | std::ios::trunc);
            diag << "stage=" << stage << " detail=" << error.what() << "\n";
        } catch (...) {
        }
        if (update) {
            update->failed(13); // ERROR_INVALID_DATA: download, chunk or digest validation failed.
        }
        return 1;
    } catch (...) {
        std::cerr << "Agent update failed stage=" << stage << "\n";
        if (update) {
            update->failed(13); // ERROR_INVALID_DATA: download, chunk or digest validation failed.
        }
        return 1;
    }
}
} // namespace ultraterimal::agent
