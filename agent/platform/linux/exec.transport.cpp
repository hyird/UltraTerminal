#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "platform/linux/posix.transport.h"
#include "platform/platform.transport.h"
#include "ultraterimal/protocol/automation.protocol.h"

namespace ultraterimal::agent {
namespace {
std::string resolveExecShell() {
    for (const char* candidate : {"/bin/bash", "/usr/bin/bash", "/bin/sh"}) {
        if (::access(candidate, X_OK) == 0) {
            return candidate;
        }
    }
    return "/bin/sh";
}

void setNonBlocking(int fd) noexcept {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}
} // namespace

wire::ExecCommandResult runPlatformExec(const wire::ExecCommandRequest& request, ruvia::stop_token cancelToken) {
    wire::ExecCommandResult result;
    result.set_request_id(request.request_id() ? request.request_id() : 1);
    if (!protocol::validExecCommandRequest(request)) {
        result.set_success(false);
        result.set_error(wire::EXEC_ERROR_INVALID_REQUEST);
        result.set_exit_code(-1);
        return result;
    }
    if (cancelToken.stop_requested()) {
        result.set_success(false);
        result.set_error(wire::EXEC_ERROR_CANCELLED);
        result.set_exit_code(-1);
        return result;
    }

    if (!request.cwd().empty()) {
        struct stat st{};
        if (::stat(request.cwd().c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
            result.set_success(false);
            result.set_error(wire::EXEC_ERROR_SPAWN_FAILED);
            result.set_exit_code(-1);
            return result;
        }
    }

    int rawStdout[2]{-1, -1};
    int rawStderr[2]{-1, -1};
    if (::pipe2(rawStdout, O_CLOEXEC) != 0) {
        result.set_success(false);
        result.set_error(wire::EXEC_ERROR_SPAWN_FAILED);
        result.set_exit_code(-1);
        return result;
    }
    UniqueFd stdoutRead(rawStdout[0]);
    UniqueFd stdoutWrite(rawStdout[1]);

    if (::pipe2(rawStderr, O_CLOEXEC) != 0) {
        result.set_success(false);
        result.set_error(wire::EXEC_ERROR_SPAWN_FAILED);
        result.set_exit_code(-1);
        return result;
    }
    UniqueFd stderrRead(rawStderr[0]);
    UniqueFd stderrWrite(rawStderr[1]);

    const std::string shell = resolveExecShell();
    std::string fallbackHome;
    if (request.cwd().empty()) {
        long pwBufLen = ::sysconf(_SC_GETPW_R_SIZE_MAX);
        if (pwBufLen <= 0 || pwBufLen > 65536) {
            pwBufLen = 4096;
        }
        std::vector<char> pwBuf(static_cast<std::size_t>(pwBufLen));
        struct passwd pwd{};
        struct passwd* resultPw = nullptr;
        if (::getpwuid_r(::geteuid(), &pwd, pwBuf.data(), pwBuf.size(), &resultPw) == 0 &&
            resultPw && resultPw->pw_dir && resultPw->pw_dir[0] != '\0') {
            fallbackHome = resultPw->pw_dir;
        }
    }

    std::vector<std::string> envStrings;
    for (char** envp = ::environ; envp && *envp; ++envp) {
        const std::string_view entry(*envp);
        if (!isSystemdNotifyEnv(entry)) {
            envStrings.emplace_back(entry);
        }
    }
    std::vector<char*> envPtrs;
    envPtrs.reserve(envStrings.size() + 1);
    for (auto& s : envStrings) {
        envPtrs.push_back(s.data());
    }
    envPtrs.push_back(nullptr);

    int childOutFd = stdoutWrite.get();
    int childErrFd = stderrWrite.get();
    const pid_t child = ::fork();
    if (child < 0) {
        result.set_success(false);
        result.set_error(wire::EXEC_ERROR_SPAWN_FAILED);
        result.set_exit_code(-1);
        return result;
    }

    if (child == 0) {
        sigset_t empty{};
        sigemptyset(&empty);
        (void)::sigprocmask(SIG_SETMASK, &empty, nullptr);
        for (const int sig : {SIGINT, SIGQUIT, SIGTERM, SIGHUP, SIGTSTP, SIGTTIN, SIGTTOU, SIGPIPE, SIGCHLD}) {
            (void)::signal(sig, SIG_DFL);
        }
        ::setsid();
        if (!relocateFdAboveStdio(childOutFd) || !relocateFdAboveStdio(childErrFd)) {
            ::_exit(126);
        }
        const int devNull = ::open("/dev/null", O_RDONLY);
        if (devNull >= 0) {
            if (::dup2(devNull, STDIN_FILENO) < 0) {
                ::_exit(126);
            }
            if (devNull > STDERR_FILENO) {
                ::close(devNull);
            }
        }
        if (::dup2(childOutFd, STDOUT_FILENO) < 0 || ::dup2(childErrFd, STDERR_FILENO) < 0) {
            ::_exit(126);
        }
        closeInheritedFds(STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO);
        if (!request.cwd().empty()) {
            if (::chdir(request.cwd().c_str()) != 0) {
                ::_exit(125);
            }
        } else if (!fallbackHome.empty()) {
            (void)::chdir(fallbackHome.c_str());
        }
        char* const argv[] = {const_cast<char*>(shell.c_str()), const_cast<char*>("-c"), const_cast<char*>(request.command().c_str()), nullptr};
        ::execve(shell.c_str(), argv, envPtrs.data());
        ::_exit(127);
    }

    stdoutWrite.reset();
    stderrWrite.reset();
    setNonBlocking(stdoutRead.get());
    setNonBlocking(stderrRead.get());

    const std::size_t budget = request.max_output_bytes()
                                   ? std::min<std::size_t>(request.max_output_bytes(), protocol::kMaximumExecOutputBytes)
                                   : protocol::kDefaultExecOutputBytes;
    const std::uint32_t timeoutMs = request.timeout_ms()
                                        ? std::clamp(request.timeout_ms(), protocol::kMinimumExecTimeoutMs, protocol::kMaximumExecTimeoutMs)
                                        : protocol::kDefaultExecTimeoutMs;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);

    std::string stdoutData;
    std::string stderrData;
    bool truncated = false;
    bool timedOut = false;
    bool cancelled = false;

    auto drainFd = [&](UniqueFd& fd, std::string& target) {
        std::array<char, 4096> buffer{};
        while (fd) {
            const ssize_t n = ::read(fd.get(), buffer.data(), buffer.size());
            if (n > 0) {
                const std::size_t total = stdoutData.size() + stderrData.size();
                if (total < budget) {
                    const std::size_t take = std::min(static_cast<std::size_t>(n), budget - total);
                    target.append(buffer.data(), take);
                    if (take < static_cast<std::size_t>(n)) {
                        truncated = true;
                    }
                } else {
                    truncated = true;
                }
                continue;
            }
            if (n == 0) {
                fd.reset();
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            fd.reset();
            break;
        }
    };

    const long long maxPollSliceMs = cancelToken.stoppable() ? 100 : 1000;
    while (stdoutRead || stderrRead) {
        if (cancelToken.stop_requested()) {
            cancelled = true;
            break;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            timedOut = true;
            break;
        }
        const auto remainingMs = std::max<long long>(1, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        std::array<struct pollfd, 2> fds{};
        nfds_t count = 0;
        if (stdoutRead) {
            fds[count++] = {stdoutRead.get(), POLLIN, 0};
        }
        if (stderrRead) {
            fds[count++] = {stderrRead.get(), POLLIN, 0};
        }
        const int ready = ::poll(fds.data(), count, static_cast<int>(std::min(remainingMs, maxPollSliceMs)));
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (stdoutRead) {
            drainFd(stdoutRead, stdoutData);
        }
        if (stderrRead) {
            drainFd(stderrRead, stderrData);
        }
    }

    int status = 0;
    bool reaped = false;
    stdoutRead.reset();
    stderrRead.reset();

    while (!timedOut && !cancelled && !reaped) {
        if (cancelToken.stop_requested()) {
            cancelled = true;
            break;
        }
        const pid_t w = ::waitpid(child, &status, WNOHANG);
        if (w == child || (w < 0 && errno != EINTR)) {
            reaped = true;
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            timedOut = true;
            break;
        }
        sleepMilliseconds(10);
    }

    if ((timedOut || cancelled) && !reaped) {
        // Kill the entire process group before reaping child so PID reuse cannot occur
        // and grandchildren holding pipes or running in background are terminated.
        (void)::kill(-child, SIGTERM);
        for (int attempt = 0; attempt < 10; ++attempt) {
            const pid_t w = ::waitpid(child, &status, WNOHANG);
            if (w == child || (w < 0 && errno == ECHILD)) {
                reaped = true;
                break;
            }
            sleepMilliseconds(20);
        }
        (void)::kill(-child, SIGKILL);
    }

    while (!reaped) {
        const pid_t w = ::waitpid(child, &status, 0);
        if (w == child || (w < 0 && errno != EINTR)) {
            reaped = true;
        }
    }

    int exitCode = -1;
    if (!timedOut && !cancelled) {
        if (WIFEXITED(status)) {
            exitCode = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
            exitCode = 128 + WTERMSIG(status);
        }
    }

    result.set_success(!timedOut && !cancelled);
    result.set_error(cancelled ? wire::EXEC_ERROR_CANCELLED : (timedOut ? wire::EXEC_ERROR_TIMEOUT : wire::EXEC_ERROR_NONE));
    result.set_exit_code(exitCode);
    result.set_stdout_data(std::move(stdoutData));
    result.set_stderr_data(std::move(stderrData));
    result.set_truncated(truncated);
    result.set_timed_out(timedOut);
    return result;
}
} // namespace ultraterimal::agent
