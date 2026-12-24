#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "ultraterimal/protocol/update.protocol.h"

namespace ultraterimal::agent {
// The service owns admission/acknowledgment. A separate updater process reads
// the immutable reservation and publishes exactly one outcome for that ID.
class UpdateJournal {
  public:
    explicit UpdateJournal(std::filesystem::path directory) : directory_(std::move(directory)) {}
    struct Pending {
        std::vector<wire::AgentUpdateResult> results;
        bool running = false;
    };
    static constexpr std::size_t kCapacity = 32;

    // False means an existing operation, a replay, or a durable BUSY reply.
    bool reserve(const wire::AgentUpdate& request) const;
    std::optional<wire::AgentUpdate> launchRequest() const;
    void finish(std::string_view operationId, std::uint32_t code) const;
    Pending pending() const;
    bool acknowledge(std::string_view operationId) const;

  private:
    std::optional<wire::AgentUpdate> operation() const;
    std::filesystem::path directory_;
};
} // namespace ultraterimal::agent
