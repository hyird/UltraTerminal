#pragma once
#include <filesystem>
#include <map>
#include <string>

#include "control.runtime.h"
#include "control_queue.runtime.h"
#include "control_tasks.runtime.h"
#include "features/logging/log.runtime.h"
#include "features/terminal/terminal.runtime.h"
#ifdef _WIN32
#include "features/desktop/session.runtime.h"
#endif

namespace ultraterimal::agent {
class ControlSessions {
  public:
    ControlSessions(ControlTasks& tasks, ControlSendQueue& replies, ControlStatistics& statistics, AgentLogBuffer& logs)
        : tasks_(tasks), replies_(replies), statistics_(statistics), logs_(logs) {}
    void open(const wire::Envelope& grant, const ConnectionConfig& config, const std::string& credential,
              const std::filesystem::path& executable, ConsoleSessionEvents* events);
    void close(const std::string& id);
    void cancel();

  private:
    void reject(const std::string& id, const char* code, const char* message);
    template <typename Session, typename... Args>
    bool start(std::map<std::string, Session>& sessions, const wire::Envelope& grant, const ConnectionConfig& config, const std::string& credential, Args&&... args);

    ControlTasks& tasks_;
    ControlSendQueue& replies_;
    ControlStatistics& statistics_;
    AgentLogBuffer& logs_;
    std::map<std::string, TerminalSession> terminals_;
#ifdef _WIN32
    std::map<std::string, DesktopSession> desktops_;
#endif
};
} // namespace ultraterimal::agent
