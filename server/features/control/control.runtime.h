#pragma once
#include <channel.h>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <one_shot.h>
#include <optional>
#include <string>
#include <task.h>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ultraterimal/protocol/automation.protocol.h"
#include "ultraterimal/protocol/file.protocol.h"
#include "ultraterimal/protocol/message.protocol.h"

namespace ultraterimal::server {
// All access belongs to the gateway Worker, including sequence allocation and queue accounting.
class ControlConnection {
  public:
    explicit ControlConnection(ruvia::worker_ref worker);
    bool ready = false;
    wire::Capabilities capabilities;
    std::string agentVersion;
    std::string platform = "windows-x64";
    bool updatePending = false;
    bool enqueue(wire::Envelope message);
    ruvia::task<std::optional<std::string>> receive(ruvia::stop_token stop);
    void close();
    ruvia::task<std::optional<wire::WindowsLoginResult>> windowsLogin(wire::WindowsLoginRequest request);
    bool windowsLoginReply(const wire::WindowsLoginResult& result);
    bool enqueueRestart(wire::WindowsRestartRequest request);
    bool windowsRestartReply(const wire::WindowsRestartResult& result);
    std::vector<std::string> restartOperations() const;
    ruvia::task<std::optional<wire::FileListResult>> fileList(wire::FileListRequest request);
    bool fileListReply(const wire::FileListResult& result);
    ruvia::task<std::optional<wire::FileStatResult>> fileStat(wire::FileStatRequest request);
    bool fileStatReply(const wire::FileStatResult& result);
    bool enqueueFileTransfer(wire::FileTransferStart request);
    ruvia::task<std::optional<wire::ExecCommandResult>> execCommand(wire::ExecCommandRequest request);
    bool execCommandReply(const wire::ExecCommandResult& result);
    ruvia::task<std::optional<wire::DesktopActionResult>> desktopAction(wire::DesktopActionRequest request);
    bool desktopActionReply(const wire::DesktopActionResult& result);
    bool enqueueDesktopSnapshot(wire::DesktopSnapshotStart request);

  private:
    template <typename Response>
    struct PendingRequests {
        std::unordered_map<std::uint64_t, ruvia::one_shot_completion<Response>> pending;
        std::uint64_t nextId = 0;

        template <typename BuildEnvelope>
        ruvia::task<std::optional<Response>> send(ControlConnection& owner, std::size_t maxPending, std::chrono::milliseconds timeout, BuildEnvelope&& build) {
            if (pending.size() >= maxPending || nextId == std::numeric_limits<std::uint64_t>::max()) {
                co_return std::nullopt;
            }
            const auto id = ++nextId;
            auto [completion, receiver] = ruvia::make_one_shot<Response>(owner.worker_);
            pending.emplace(id, std::move(completion));
            struct Guard {
                std::unordered_map<std::uint64_t, ruvia::one_shot_completion<Response>>& map;
                std::uint64_t id;
                ~Guard() { map.erase(id); }
            } guard{pending, id};
            if (!owner.enqueue(build(id))) {
                co_return std::nullopt;
            }
            auto result = co_await receiver.wait({.timeout_ = timeout});
            if (!result.has_value()) {
                co_return std::nullopt;
            }
            co_return std::move(result).take_value();
        }

        bool reply(std::uint64_t id, const Response& result) {
            if (!id || id > nextId) {
                return false;
            }
            if (const auto it = pending.find(id); it != pending.end()) {
                auto completion = std::move(it->second);
                pending.erase(it);
                (void)completion.complete(result);
            }
            return true;
        }

        template <typename MakeCancelled>
        void closeAll(MakeCancelled&& makeCancelled) {
            for (auto& [id, completion] : pending) {
                (void)completion.complete(makeCancelled(id));
            }
            pending.clear();
        }
    };

    ruvia::worker_ref worker_;
    std::optional<ruvia::one_shot_completion<wire::WindowsLoginResult>> loginPending_;
    std::uint64_t loginRequest_ = 0;
    PendingRequests<wire::FileListResult> fileListPending_;
    PendingRequests<wire::FileStatResult> fileStatPending_;
    PendingRequests<wire::ExecCommandResult> execPending_;
    PendingRequests<wire::DesktopActionResult> desktopActionPending_;
    std::deque<std::string> sentRestartOperations_;
    std::pair<ruvia::channel_sender<std::string>, ruvia::channel_receiver<std::string>> queue_;
    std::uint64_t sequence_ = 1; // WELCOME uses sequence 1 before the writer starts sending.
    std::size_t queuedBytes_ = 0;
};
} // namespace ultraterimal::server
