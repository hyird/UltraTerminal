#include "control_sessions.runtime.h"

#include <exception>
#include <stdexcept>
#include <type_traits>
#include <utility>

#ifdef _WIN32
#include <windows.h>

#include "platform/windows/desktop_launch.transport.h"
#endif

namespace ultraterimal::agent {
void ControlSessions::reject(const std::string& id, const char* code, const char* message) {
    wire::Envelope response;
    response.set_session_id(id);
    response.mutable_session_error()->set_code(code);
    response.mutable_session_error()->set_message(message);
    replies_.enqueue(std::move(response));
    ++statistics_.rejectedSessions;
}

// A retiring session stays indexed until its completion returns to the owner.
// This prevents a late close from erasing another grant with the same ID.
template <typename Session, typename... Args>
bool ControlSessions::start(std::map<std::string, Session>& sessions, const wire::Envelope& grant, const ConnectionConfig& config, const std::string& credential, Args&&... args) {
    const auto target = tasks_.sessionLoop(grant.session_id());
    const auto [it, inserted] = sessions.try_emplace(grant.session_id(), target, config, grant, std::forward<Args>(args)...);
    if (!inserted) {
        throw std::runtime_error("Duplicate active session");
    }
    const auto complete = [this, it, &sessions](std::exception_ptr failure, auto result) {
        const auto session = sessions.extract(it);
        const auto& id = session.key();
        ++statistics_.completedSessions;
        constexpr bool terminal = std::is_same_v<Session, TerminalSession>;
        if (failure) {
            result.terminal.Clear();
            result.terminal.set_session_id(id);
            result.terminal.mutable_session_error()->set_code(terminal ? "terminal_failed" : "desktop_failed");
            result.terminal.mutable_session_error()->set_message(terminal ? "Terminal session failed" : "Desktop session failed");
        }
#ifdef _WIN32
        if constexpr (!terminal) {
            if (sessions.empty()) {
                (void)SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
            }
            logs_.record(result.terminal.has_session_error() ? wire::AgentLog::DESKTOP_FAILED : wire::AgentLog::DESKTOP_ENDED,
                         id, result.exitCode, result.forcedExit, result.fault ? &*result.fault : nullptr);
        }
#endif
        replies_.enqueue(std::move(result.terminal));
    };
    try {
        if (tasks_.spawn(ControlTask::kAsync, target, [&] { return it->second.run(credential); }, complete)) {
            ++statistics_.startedSessions;
            return true;
        }
    } catch (...) {
        sessions.erase(it);
        throw;
    }
    sessions.erase(it);
    reject(grant.session_id(), "device_busy", "Session worker is busy");
    return false;
}

void ControlSessions::open(const wire::Envelope& grant, const ConnectionConfig& config, const std::string& credential,
                           const std::filesystem::path& executable, ConsoleSessionEvents* events) {
    const auto& id = grant.session_id();
    if (grant.session_open().kind() == wire::SSH) {
        try {
            start(terminals_, grant, config, credential);
        } catch (const std::invalid_argument&) {
            reject(id, "invalid_session", "Invalid terminal session grant");
        }
        return;
    }
    const char* rejection = "capability_unavailable";
#ifdef _WIN32
    if (!executable.empty() && grant.session_open().kind() == wire::DESKTOP) {
        const auto selected = currentDesktopSession();
        if (!selected || selected == 0xffffffff) {
            rejection = "desktop_unavailable";
        } else if (desktops_.size() >= 2) {
            // One foreground desktop and its retiring predecessor.
            rejection = "device_busy";
        } else {
            if (!start(desktops_, grant, config, credential, executable, selected, events, tasks_.pool())) {
                logs_.record(wire::AgentLog::DESKTOP_REJECTED, id);
                return;
            }
            for (auto& [key, previous] : desktops_) {
                if (key != id) {
                    previous.stop();
                }
            }
            logs_.record(wire::AgentLog::DESKTOP_STARTED, id);
            return;
        }
    }
#else
    (void)executable;
    (void)events;
#endif
    logs_.record(wire::AgentLog::DESKTOP_REJECTED, id);
    reject(id, rejection, "Requested session cannot be started");
}

void ControlSessions::close(const std::string& id) {
#ifdef _WIN32
    if (const auto found = desktops_.find(id); found != desktops_.end()) {
        found->second.stop();
    }
#endif
    if (const auto found = terminals_.find(id); found != terminals_.end()) {
        found->second.stop();
    }
}

void ControlSessions::cancel() {
#ifdef _WIN32
    for (auto& [id, session] : desktops_) {
        session.stop();
    }
#endif
    for (auto& [id, session] : terminals_) {
        session.stop();
    }
}
} // namespace ultraterimal::agent
