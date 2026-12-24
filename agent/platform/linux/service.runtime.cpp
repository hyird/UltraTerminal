#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <vector>

#include "platform/linux/posix.transport.h"
#include "platform/platform.transport.h"

namespace ultraterimal::agent {
namespace {
constexpr const char* kServiceUnit = "/etc/systemd/system/ultraterimal-agent.service";
constexpr const char* kServiceName = "ultraterimal-agent.service";

const char* systemctlPath() {
    if (const char* path = findSystemctlPath()) {
        return path;
    }
    throw std::runtime_error("systemctl is unavailable");
}

std::string escapeSystemdExecArg(std::string_view value) {
    if (value.empty() || value.find('\0') != std::string_view::npos ||
        value.find('\n') != std::string_view::npos || value.find('\r') != std::string_view::npos) {
        throw std::runtime_error("Invalid agent executable path for systemd unit");
    }
    std::string escaped;
    escaped.reserve(value.size() + 8);
    escaped.push_back('"');
    for (const char ch : value) {
        if (ch == '\\' || ch == '"') {
            escaped.push_back('\\');
            escaped.push_back(ch);
        } else if (ch == '%') {
            escaped.append("%%");
        } else {
            escaped.push_back(ch);
        }
    }
    escaped.push_back('"');
    return escaped;
}

int runSystemTool(const char* exe, std::initializer_list<const char*> args, std::string* capturedStdout = nullptr) {
    std::vector<char*> argv;
    argv.reserve(args.size() + 2);
    argv.push_back(const_cast<char*>(exe));
    for (const char* arg : args) {
        argv.push_back(const_cast<char*>(arg));
    }
    argv.push_back(nullptr);

    int pipeFds[2]{-1, -1};
    if (capturedStdout && ::pipe2(pipeFds, O_CLOEXEC) != 0) {
        throw std::system_error(errno, std::system_category(), "pipe2");
    }
    auto* const arguments = argv.data();
    const pid_t pid = ::fork();
    if (pid < 0) {
        if (capturedStdout) {
            ::close(pipeFds[0]);
            ::close(pipeFds[1]);
        }
        throw std::system_error(errno, std::system_category(), "fork systemd command");
    }
    if (pid == 0) {
        if (capturedStdout) {
            ::close(pipeFds[0]);
            if (::dup2(pipeFds[1], STDOUT_FILENO) < 0) {
                ::_exit(127);
            }
            ::close(pipeFds[1]);
        }
        sigset_t empty{};
        sigemptyset(&empty);
        (void)::sigprocmask(SIG_SETMASK, &empty, nullptr);
        closeInheritedFds(STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO);
        ::execv(exe, arguments);
        ::_exit(127);
    }
    if (capturedStdout) {
        ::close(pipeFds[1]);
        char buf[256];
        for (;;) {
            const ssize_t n = ::read(pipeFds[0], buf, sizeof(buf));
            if (n > 0) {
                capturedStdout->append(buf, static_cast<std::size_t>(n));
            } else if (n == 0 || errno != EINTR) {
                break;
            }
        }
        ::close(pipeFds[0]);
        while (!capturedStdout->empty() && (capturedStdout->back() == '\n' || capturedStdout->back() == '\r')) {
            capturedStdout->pop_back();
        }
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            throw std::system_error(errno, std::system_category(), "waitpid systemd command");
        }
    }
    if (!WIFEXITED(status)) {
        return 128;
    }
    return WEXITSTATUS(status);
}

int runSystemctl(std::initializer_list<const char*> args, std::string* capturedStdout = nullptr) {
    return runSystemTool(systemctlPath(), args, capturedStdout);
}

pid_t servicePid() {
    std::string output;
    if (runSystemctl({"show", "--property=MainPID", "--value", kServiceName}, &output) != 0) {
        return 0;
    }
    pid_t pid = 0;
    const auto end = output.data() + output.size();
    const auto parsed = std::from_chars(output.data(), end, pid);
    return parsed.ec == std::errc{} && parsed.ptr == end && pid > 1 ? pid : 0;
}

void notifySystemd(std::string_view message) noexcept {
    const char* socketPath = std::getenv("NOTIFY_SOCKET");
    if (!socketPath || socketPath[0] == '\0') {
        return;
    }
    const std::size_t pathLen = std::strlen(socketPath);
    if (pathLen >= sizeof(sockaddr_un::sun_path)) {
        return;
    }
    const int fd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return;
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, socketPath, pathLen);
    if (addr.sun_path[0] == '@') {
        addr.sun_path[0] = '\0';
    }
    const socklen_t addrLen = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + pathLen);
    (void)::sendto(fd, message.data(), message.size(), MSG_NOSIGNAL, reinterpret_cast<const sockaddr*>(&addr), addrLen);
    ::close(fd);
}
} // namespace

bool launchUpdateUnit(const std::filesystem::path& executable) {
    if (servicePid() != ::getpid()) {
        return false; // A foreground --connect process must never replace a service.
    }
    const auto* runner = ::access("/usr/bin/systemd-run", X_OK) == 0 ? "/usr/bin/systemd-run" : "/bin/systemd-run";
    // Do not wait for the installation here. Type=exec waits for execve,
    // and the new unit survives the service cgroup's stop/restart.
    return runSystemTool(runner, {"--quiet", "--collect", "--no-ask-password", "--property=Type=exec", "--property=UMask=0077", "--property=RuntimeMaxSec=8min", "--", executable.c_str(), "--apply-update"}) == 0;
}

bool serviceUsesImage(const std::filesystem::path& executable) {
    const auto pid = servicePid();
    std::error_code error;
    return pid && std::filesystem::equivalent("/proc/" + std::to_string(pid) + "/exe", executable, error);
}

bool restartAgentService() {
    return runSystemctl({"restart", kServiceName}) == 0;
}

std::filesystem::path agentExecutablePath() {
    return std::filesystem::canonical("/proc/self/exe");
}

std::filesystem::path serviceConfigPath() {
    const std::filesystem::path systemConfig("/etc/ultraterimal/agent.json");
    std::error_code ignored;
    if (std::filesystem::exists(systemConfig, ignored)) {
        return systemConfig;
    }
    return agentExecutablePath().parent_path() / "agent.json";
}

void dispatchService(ServiceTask task) {
    if (::isatty(STDIN_FILENO) != 0 && !std::getenv("NOTIFY_SOCKET") && !std::getenv("INVOCATION_ID")) {
        throw std::runtime_error("Use --connect for interactive execution; --service runs under systemd");
    }
    sigset_t mask{};
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    if (::pthread_sigmask(SIG_BLOCK, &mask, nullptr) != 0) {
        throw std::runtime_error("Cannot block service termination signals");
    }

    std::stop_source stopSource;
    std::jthread signalWatcher([&](std::stop_token watcherStop) {
        while (!watcherStop.stop_requested()) {
            timespec timeout{0, 250000000L};
            const int sig = ::sigtimedwait(&mask, nullptr, &timeout);
            if (sig == SIGTERM || sig == SIGINT) {
                stopSource.request_stop();
                break;
            }
        }
    });

    notifySystemd("READY=1\n");
    ConsoleSessionEvents events;
    try {
        task(stopSource.get_token(), events);
    } catch (...) {
        notifySystemd("STOPPING=1\n");
        signalWatcher.request_stop();
        throw;
    }
    notifySystemd("STOPPING=1\n");
    signalWatcher.request_stop();
}

void installService() {
    if (::geteuid() != 0) {
        throw std::runtime_error("Administrator (root) privileges are required");
    }
    const auto exe = agentExecutablePath();
    const std::string escapedExe = escapeSystemdExecArg(exe.string());
    const std::string unitContent =
        "[Unit]\n"
        "Description=Ultraterimal Agent\n"
        "After=network-online.target\n"
        "Wants=network-online.target\n\n"
        "[Service]\n"
        "Type=notify\n"
        "ExecStart=" +
        escapedExe +
        " --service\n"
        "Restart=always\n"
        "RestartSec=3\n"
        "LimitNOFILE=65536\n\n"
        "[Install]\n"
        "WantedBy=multi-user.target\n";

    const std::string tempPath = std::string(kServiceUnit) + ".tmp." + std::to_string(::getpid());
    UniqueFd fd(::open(tempPath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644));
    if (!fd) {
        throw std::system_error(errno, std::system_category(), "Create temporary systemd unit file");
    }
    try {
        std::size_t written = 0;
        while (written < unitContent.size()) {
            const ssize_t n = ::write(fd.get(), unitContent.data() + written, unitContent.size() - written);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                throw std::system_error(errno, std::system_category(), "Write systemd unit file");
            }
            written += static_cast<std::size_t>(n);
        }
        while (::fsync(fd.get()) != 0) {
            if (errno == EINTR) {
                continue;
            }
            throw std::system_error(errno, std::system_category(), "Sync systemd unit file");
        }
        (void)::fchmod(fd.get(), 0644);
        fd.reset();
        if (::rename(tempPath.c_str(), kServiceUnit) != 0) {
            throw std::system_error(errno, std::system_category(), "Install systemd unit file");
        }
    } catch (...) {
        fd.reset();
        (void)::unlink(tempPath.c_str());
        throw;
    }
    if (runSystemctl({"daemon-reload"}) != 0 || runSystemctl({"enable", kServiceName}) != 0) {
        throw std::runtime_error("Cannot enable systemd service");
    }
}

void uninstallService() {
    if (::geteuid() != 0) {
        throw std::runtime_error("Administrator (root) privileges are required");
    }
    (void)runSystemctl({"stop", kServiceName});
    (void)runSystemctl({"disable", kServiceName});
    std::error_code ignored;
    std::filesystem::remove(kServiceUnit, ignored);
    (void)runSystemctl({"daemon-reload"});
}

void startService() {
    if (::geteuid() != 0) {
        throw std::runtime_error("Administrator (root) privileges are required");
    }
    if (runSystemctl({"start", kServiceName}) != 0) {
        throw std::runtime_error("Cannot start systemd service");
    }
}

void stopService() {
    if (::geteuid() != 0) {
        throw std::runtime_error("Administrator (root) privileges are required");
    }
    if (runSystemctl({"stop", kServiceName}) != 0) {
        throw std::runtime_error("Cannot stop systemd service");
    }
}

std::string serviceStatus() {
    std::error_code ignored;
    if (!std::filesystem::exists(kServiceUnit, ignored)) {
        return "not_installed";
    }
    std::string out;
    const int code = runSystemctl({"is-active", kServiceName}, &out);
    if (code == 0 && out == "active") {
        return "running";
    }
    return out.empty() ? "stopped" : out;
}
} // namespace ultraterimal::agent
