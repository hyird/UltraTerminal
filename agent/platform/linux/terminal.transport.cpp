#include <algorithm>
#include <array>
#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/posix/stream_descriptor.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <future>
#include <memory>
#include <mutex>
#include <pwd.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <system_error>
#include <termios.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include <ruvia/asio_bridge.h>
#include <ruvia/worker_pool.h>

#include "platform/linux/posix.transport.h"
#include "platform/platform.transport.h"
#include "ultraterimal/protocol/message.protocol.h"

namespace ultraterimal::agent {
namespace {
struct UserAccountInfo {
    std::string shell;
    std::string home;
};

UserAccountInfo resolveUserAccount() {
    UserAccountInfo info;
    struct passwd pwd{};
    struct passwd* pw = nullptr;
    std::array<char, 4096> buf{};
    if (::getpwuid_r(::geteuid(), &pwd, buf.data(), buf.size(), &pw) == 0 && pw) {
        if (pw->pw_dir && pw->pw_dir[0] != '\0') {
            info.home = pw->pw_dir;
        }
        if (pw->pw_shell && pw->pw_shell[0] == '/' && ::access(pw->pw_shell, X_OK) == 0) {
            info.shell = pw->pw_shell;
        }
    }
    if (const char* envShell = std::getenv("SHELL"); envShell && envShell[0] == '/' && ::access(envShell, X_OK) == 0) {
        info.shell = envShell;
    }
    if (info.shell.empty()) {
        for (const char* candidate : {"/bin/bash", "/usr/bin/bash", "/bin/sh"}) {
            if (::access(candidate, X_OK) == 0) {
                info.shell = candidate;
                break;
            }
        }
    }
    if (info.shell.empty()) {
        info.shell = "/bin/sh";
    }
    return info;
}

void forceReapChild(pid_t target) noexcept {
    if (target <= 0) {
        return;
    }
    (void)::kill(-target, SIGKILL);
    int status = 0;
    while (::waitpid(target, &status, 0) < 0 && errno == EINTR) {
    }
}

void scheduleBoundedReap(ruvia::event_loop_ref loop, pid_t target) noexcept {
    if (target <= 0) {
        return;
    }
    struct ReapState : std::enable_shared_from_this<ReapState> {
        asio::steady_timer timer;
        pid_t pid;
        int attemptsRemaining = 10;

        ReapState(const asio::any_io_executor& executor, pid_t childPid) : timer(executor), pid(childPid) {}

        ~ReapState() {
            if (pid > 0) {
                forceReapChild(pid);
                pid = -1;
            }
        }

        void poll() {
            if (pid <= 0) {
                return;
            }
            int status = 0;
            const pid_t res = ::waitpid(pid, &status, WNOHANG);
            if (res == pid || (res < 0 && errno == ECHILD)) {
                pid = -1;
                return;
            }
            if (attemptsRemaining <= 0) {
                forceReapChild(pid);
                pid = -1;
                return;
            }
            --attemptsRemaining;
            timer.expires_after(std::chrono::milliseconds(10));
            timer.async_wait([self = shared_from_this()](const asio::error_code& ec) {
                if (ec) {
                    if (self->pid > 0) {
                        forceReapChild(self->pid);
                        self->pid = -1;
                    }
                    return;
                }
                self->poll();
            });
        }
    };

    try {
        if (!loop.valid()) {
            forceReapChild(target);
            return;
        }
        auto startReap = [executor = ruvia::asio_executor(loop), target]() noexcept {
            try {
                auto state = std::make_shared<ReapState>(executor, target);
                state->poll();
            } catch (...) {
                forceReapChild(target);
            }
        };
        if (loop.worker().is_current()) {
            startReap();
            return;
        }
        if (!loop.defer_cleanup(std::move(startReap))) {
            forceReapChild(target);
        }
    } catch (...) {
        forceReapChild(target);
    }
}

class LinuxTerminal final : public PlatformTerminal {
  public:
    LinuxTerminal(ruvia::event_loop_ref loop, std::string shellPath, std::vector<std::string> shellArgs, std::string homeDir)
        : loop_(loop), pty_(ruvia::asio_executor(loop)) {
        UniqueFd master(::posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC));
        if (!master) {
            throw std::system_error(errno, std::system_category(), "posix_openpt");
        }
        if (::grantpt(master.get()) != 0 || ::unlockpt(master.get()) != 0) {
            throw std::system_error(errno, std::system_category(), "grantpt/unlockpt");
        }
        char slaveName[128]{};
        if (::ptsname_r(master.get(), slaveName, sizeof(slaveName)) != 0) {
            throw std::system_error(errno, std::system_category(), "ptsname_r");
        }

        struct winsize ws{25, 80, 0, 0};
        (void)::ioctl(master.get(), TIOCSWINSZ, &ws);

        std::vector<std::string> envStrings;
        for (char** envp = ::environ; envp && *envp; ++envp) {
            const std::string_view entry(*envp);
            if (!isSystemdNotifyEnv(entry) && !entry.starts_with("TERM=") && (homeDir.empty() || !entry.starts_with("HOME="))) {
                envStrings.emplace_back(entry);
            }
        }
        envStrings.emplace_back("TERM=xterm-256color");
        if (!homeDir.empty()) {
            envStrings.emplace_back("HOME=" + homeDir);
        }
        std::vector<char*> envPtrs;
        envPtrs.reserve(envStrings.size() + 1);
        for (auto& s : envStrings) {
            envPtrs.push_back(s.data());
        }
        envPtrs.push_back(nullptr);

        std::vector<char*> argv;
        argv.reserve(shellArgs.size() + 2);
        argv.push_back(shellPath.data());
        for (auto& arg : shellArgs) {
            argv.push_back(arg.data());
        }
        argv.push_back(nullptr);

        const pid_t child = ::fork();
        if (child < 0) {
            throw std::system_error(errno, std::system_category(), "fork pty child");
        }
        if (child == 0) {
            sigset_t empty{};
            sigemptyset(&empty);
            (void)::sigprocmask(SIG_SETMASK, &empty, nullptr);
            for (const int sig : {SIGINT, SIGQUIT, SIGTERM, SIGHUP, SIGTSTP, SIGTTIN, SIGTTOU, SIGPIPE, SIGCHLD}) {
                (void)::signal(sig, SIG_DFL);
            }
            ::setsid();
            int slave = ::open(slaveName, O_RDWR);
            if (slave < 0 || !relocateFdAboveStdio(slave)) {
                ::_exit(126);
            }
            (void)::ioctl(slave, TIOCSCTTY, 0);
            if (::dup2(slave, STDIN_FILENO) < 0 || ::dup2(slave, STDOUT_FILENO) < 0 || ::dup2(slave, STDERR_FILENO) < 0) {
                ::_exit(126);
            }
            if (slave > STDERR_FILENO) {
                ::close(slave);
            }
            closeInheritedFds(STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO);
            if (!homeDir.empty()) {
                (void)::chdir(homeDir.c_str());
            }
            ::execve(shellPath.c_str(), argv.data(), envPtrs.data());
            ::_exit(127);
        }

        struct ChildGuard {
            pid_t pid;
            ~ChildGuard() {
                if (pid > 0) {
                    forceReapChild(pid);
                }
            }
        } childGuard{child};

        const int flags = ::fcntl(master.get(), F_GETFL, 0);
        if (flags >= 0) {
            (void)::fcntl(master.get(), F_SETFL, flags | O_NONBLOCK);
        }
        pty_.assign(master.get());
        masterFd_ = master.release();
        pid_ = child;
        childGuard.pid = -1;
    }

    ~LinuxTerminal() override { close(); }

    asio::awaitable<std::string> read() override {
        asio::error_code ec;
        const auto count = co_await pty_.async_read_some(asio::buffer(readBuffer_), asio::redirect_error(asio::use_awaitable, ec));
        if (ec || count == 0) {
            co_return std::string{};
        }
        co_return std::string(readBuffer_.data(), count);
    }

    asio::awaitable<void> write(std::string bytes) override {
        if (bytes.empty()) {
            co_return;
        }
        co_await asio::async_write(pty_, asio::buffer(bytes), asio::use_awaitable);
    }

    void resize(std::uint32_t columns, std::uint32_t rows) override {
        std::lock_guard lock(mutex_);
        if (masterFd_ >= 0 && !closed_) {
            struct winsize ws{};
            ws.ws_col = static_cast<unsigned short>(std::clamp<std::uint32_t>(columns, 1, protocol::kMaximumTerminalColumns));
            ws.ws_row = static_cast<unsigned short>(std::clamp<std::uint32_t>(rows, 1, protocol::kMaximumTerminalRows));
            (void)::ioctl(masterFd_, TIOCSWINSZ, &ws);
        }
    }

    std::uint32_t waitExit() override {
        pid_t target = -1;
        {
            std::unique_lock lock(mutex_);
            reapCv_.wait(lock, [&] { return !reaping_; });
            if (pid_ <= 0) {
                return exitCode_;
            }
            target = std::exchange(pid_, -1);
            reapingPid_ = target;
            reaping_ = true;
        }

        int status = 0;
        bool reaped = false;
        for (int attempt = 0; attempt < 20; ++attempt) {
            const pid_t res = ::waitpid(target, &status, WNOHANG);
            if (res == target) {
                reaped = true;
                break;
            }
            if (res < 0 && errno != EINTR) {
                break;
            }
            sleepMilliseconds(25);
        }
        if (!reaped) {
            (void)::kill(-target, SIGKILL);
            for (;;) {
                const pid_t res = ::waitpid(target, &status, 0);
                if (res == target) {
                    reaped = true;
                    break;
                }
                if (res < 0 && errno != EINTR) {
                    break;
                }
            }
        }

        std::uint32_t code = 0;
        {
            std::lock_guard lock(mutex_);
            if (reaped) {
                exitCode_ = WIFEXITED(status) ? static_cast<std::uint32_t>(WEXITSTATUS(status))
                                              : (WIFSIGNALED(status) ? static_cast<std::uint32_t>(128 + WTERMSIG(status)) : 1u);
            }
            code = exitCode_;
            reapingPid_ = -1;
            reaping_ = false;
        }
        reapCv_.notify_all();
        return code;
    }

    void close() noexcept override {
        pid_t targetToReap = -1;
        pid_t targetToSignal = -1;
        {
            std::lock_guard lock(mutex_);
            if (closed_) {
                return;
            }
            closed_ = true;
            asio::error_code ignored;
            pty_.cancel(ignored);
            pty_.close(ignored);
            masterFd_ = -1;
            if (pid_ > 0) {
                targetToReap = std::exchange(pid_, -1);
            } else if (reaping_ && reapingPid_ > 0) {
                // waitExit() owns reaping this PID; only signal SIGHUP while it is unreaped.
                targetToSignal = reapingPid_;
                (void)::kill(-targetToSignal, SIGHUP);
            }
        }
        if (targetToReap > 0) {
            (void)::kill(-targetToReap, SIGHUP);
            int status = 0;
            const pid_t immediate = ::waitpid(targetToReap, &status, WNOHANG);
            if (immediate == targetToReap || (immediate < 0 && errno == ECHILD)) {
                return;
            }
            scheduleBoundedReap(loop_, targetToReap);
        }
    }

  private:
    ruvia::event_loop_ref loop_;
    std::mutex mutex_;
    std::condition_variable reapCv_;
    asio::posix::stream_descriptor pty_;
    std::array<char, 16384> readBuffer_{};
    int masterFd_ = -1;
    pid_t pid_ = -1;
    pid_t reapingPid_ = -1;
    std::uint32_t exitCode_ = 0;
    bool reaping_ = false;
    bool closed_ = false;
};
} // namespace

std::unique_ptr<PlatformTerminal> PlatformTerminal::spawn(ruvia::event_loop_ref loop) {
    auto account = resolveUserAccount();
    return std::make_unique<LinuxTerminal>(std::move(loop), std::move(account.shell), std::vector<std::string>{"-i"}, std::move(account.home));
}

TerminalDiagnostic checkLocalTerminal() {
    ruvia::worker_pool loopPool({.loop_count_ = 1, .queue_capacity_ = 16, .io_policy_ = ruvia::worker_io_policy::synchronized, .blocking_pool_ = nullptr});
    auto loop = loopPool.next_loop();
    LinuxTerminal terminal(loop, "/bin/sh", {"-c", "echo ULTRATERIMAL_CONPTY_OK"}, {});
    terminal.resize(100, 30);
    std::string output;
    loopPool.start();
    std::promise<void> done;
    auto doneFuture = done.get_future();
    asio::co_spawn(
        ruvia::asio_executor(loop),
        [&]() -> asio::awaitable<void> {
            for (;;) {
                auto chunk = co_await terminal.read();
                if (chunk.empty()) {
                    break;
                }
                if (output.size() + chunk.size() <= 65536) {
                    output += chunk;
                }
            }
        },
        [&](std::exception_ptr) { done.set_value(); });
    if (doneFuture.wait_for(std::chrono::seconds(10)) != std::future_status::ready) {
        (void)loop.defer_cleanup([&] { terminal.close(); });
        doneFuture.wait();
    }
    const std::uint32_t exitCode = terminal.waitExit();
    std::promise<void> closed;
    auto closedFuture = closed.get_future();
    if (loop.defer_cleanup([&] {
            terminal.close();
            closed.set_value();
        })) {
        closedFuture.wait();
    } else {
        terminal.close();
    }
    loopPool.join();
    return {exitCode, output.find("ULTRATERIMAL_CONPTY_OK") != std::string::npos};
}
} // namespace ultraterimal::agent
