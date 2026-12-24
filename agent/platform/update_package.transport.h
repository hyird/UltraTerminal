#pragma once
#include <cstdint>
#include <filesystem>
#include <memory>

#include "ultraterimal/protocol/update.protocol.h"

namespace ultraterimal::agent {
std::filesystem::path updatePackagePath(const std::filesystem::path& directory);
bool matchesUpdatePackage(const std::filesystem::path& path, const wire::AgentUpdate& update);

// The named package is never partial. Only an exact, authenticated descriptor
// can commit the temporary sibling; the installer verifies the file again.
class UpdatePackageWriter {
  public:
    UpdatePackageWriter(const std::filesystem::path& directory, const wire::AgentUpdate& update);
    ~UpdatePackageWriter();
    std::uint64_t bytesWritten() const noexcept;
    void write(const wire::AgentUpdateChunk& chunk);
    void commit();

  private:
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace ultraterimal::agent
