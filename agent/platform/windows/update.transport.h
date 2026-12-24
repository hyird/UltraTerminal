#pragma once
#include <cstdint>
#include <filesystem>
#include <memory>

#include "ultraterimal/protocol/update.protocol.h"

namespace ultraterimal::agent {
bool launchAgentUpdate(const std::filesystem::path& executable, const wire::AgentUpdate& update);
class WindowsAgentUpdate {
  public:
    WindowsAgentUpdate();
    ~WindowsAgentUpdate();
    const std::filesystem::path& directory() const;
    std::uint32_t install(const wire::AgentUpdate& request);

  private:
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace ultraterimal::agent
