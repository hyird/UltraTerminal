#pragma once
#include <filesystem>

#include "connection.config.h"
#include "control_queue.runtime.h"
#include "control_tasks.runtime.h"

namespace ultraterimal::agent {
struct ControlActions {
    ControlTasks& tasks;
    ControlSendQueue& replies;
    const ConnectionConfig& config;
    const std::filesystem::path& executable;

    bool handle(wire::Envelope& message);

  private:
    template <typename Work, typename Build, typename Error>
    void blocking(ControlTask kind, Work work, Build build, Error error);
    void transfer(wire::FileTransferStart& request);
    void desktop(wire::DesktopActionRequest& request);
    void snapshot(wire::DesktopSnapshotStart& request);
};
} // namespace ultraterimal::agent
