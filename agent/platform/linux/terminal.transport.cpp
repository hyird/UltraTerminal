#include <algorithm>
#include <array>
#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/posix/stream_descriptor.hpp>
#include <asio/redirect_error.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <future>
#include <mutex>
#include <pwd.h>
#include <stdexcept>
#include <string>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <system_error>
#include <termios.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "platform/platform.transport.h"
#include "ultraterimal/protocol/message.protocol.h"

namespace ultraterimal::agent {
namespace {
std::string resolveLoginShell() {
    if (const char* envShell = std::getenv("SHELL"); envShell && envShell[0] == '/' && ::access(envShell, X_OK) == 0) {
        return envShell;
    }
    struct passwd pwd{};
    struct passwd* pw = nullptr;
    std::array<char, 4096> buf{};
    if (::getpwuid_r(::geteuid(), &pwd, buf.data(), buf.size(), &pw) == 0 && pw && pw->pw_shell && pw->pw_shell[0] == '/' && ::access(pw->pw_shell, X_OK) == 0) {
        return pw->pw_shell;
    }
    for (const char* candidate : {"/bin/bash", "/usr/bin/bash", "/bin/sh"}) {
        if (::access(candidate, X_OK) == 0) {
            return candidate;
        }
    }
    return "/bin/sh";
}

void closeInheritedFds(int keepA, int keepB, int keepC) noexcept {
    // Async-signal-safe (post-fork before exec): read /proc/self/fd via raw getdents64 syscall.
    const int dirFd = ::open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd >= 0) {
        struct LinuxDirent64 {
            std::uint64_t ino;
            std::int64_t off;
            std::uint16_t reclen;
            std::uint8_t type;
            char name[1];
        };
        std::array<char, 4096> buf;
        for (;;) {
            const long bytesRead = ::syscall(SYS_getdents64, dirFd, buf.data(), buf.size());
            if (bytesRead <= 0) {
                break;
            }
            for (long pos = 0; pos < bytesRead;) {
                const auto* entry = reinterpret_cast<const LinuxDirent64*>(buf.data() + pos);
                if (entry->reclen == 0) {
                    break;
                }
                int fd = 0;
                bool valid = entry->name[0] != '\0';
                for (const char* p = entry->name; *p; ++p) {
                    if (*p < '0' || *p > '9') {
                        valid = false;
                        break;
                    }
                    fd = fd * 10 + (*p - '0');
                }
                if (valid && fd >= 3 && fd != dirFd && fd != keepA && fd != keepB && fd != keepC) {
                    ::close(fd);
                }
                pos += entry->reclen;
            }
        }
        ::close(dirFd);
        return;
    }
    long maxFd = ::sysconf(_SC_OPEN_MAX);
    if (maxFd <= 0 || maxFd > 4096) {
        maxFd = 4096;
    }
    for (int fd = 3; fd < static_cast<int>(maxFd); ++fd) {
        if (fd != keepA && fd != keepB && fd != keepC) {
            ::close(fd);
        }
    }
}

class LinuxTerminal final : public PlatformTerminal {
  public:
    LinuxTerminal(ruvia::event_loop loop, std::string shellPath, std::vector<std::string> shellArgs)
        : pty_(loop.executor()) {
        const int master = ::posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
        if (master < 0) {
            throw std::system_error(errno, std::system_category(), "posix_openpt");
        }
        struct FdGuard {
            int fd;
            ~FdGuard() {
                if (fd >= 0) {
                    ::close(fd);
                }
            }
        } masterGuard{master};

        if (::grantpt(master) != 0 || ::unlockpt(master) != 0) {
            throw std::system_error(errno, std::system_category(), "grantpt/unlockpt");
        }
        char slaveName[128]{};
        if (::ptsname_r(master, slaveName, sizeof(slaveName)) != 0) {
            throw std::system_error(errno, std::system_category(), "ptsname_r");
        }

        struct winsize ws{25, 80, 0, 0};
        (void)::ioctl(master, TIOCSWINSZ, &ws);

        std::string homeDir;
        struct passwd pwd{};
        struct passwd* pwdResult = nullptr;
        std::array<char, 4096> pwdBuf{};
        if (::getpwuid_r(::geteuid(), &pwd, pwdBuf.data(), pwdBuf.size(), &pwdResult) == 0 && pwdResult && pwdResult->pw_dir && pwdResult->pw_dir[0] != '\0') {
            homeDir = pwdResult->pw_dir;
        }
        std::vector<std::string> envStrings;
        for (char** envp = ::environ; envp && *envp; ++envp) {
            const std::string_view entry(*envp);
            if (!entry.starts_with("TERM=") && (homeDir.empty() || !entry.starts_with("HOME="))) {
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
            const int slave = ::open(slaveName, O_RDWR);
            if (slave < 0) {
                ::_exit(126);
            }
            (void)::ioctl(slave, TIOCSCTTY, 0);
            ::dup2(slave, STDIN_FILENO);
            ::dup2(slave, STDOUT_FILENO);
            ::dup2(slave, STDERR_FILENO);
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

        pid_ = child;
        masterFd_ = master;
        masterGuard.fd = -1;
        const int flags = ::fcntl(masterFd_, F_GETFL, 0);
        if (flags >= 0) {
            (void)::fcntl(masterFd_, F_SETFL, flags | O_NONBLOCK);
        }
        pty_.assign(masterFd_);
    }

    ~LinuxTerminal() override { close(); }

    asio::awaitable<std::string> read() override {
        std::array<char, 16384> buffer;
        asio::error_code ec;
        const auto count = co_await pty_.async_read_some(asio::buffer(buffer), asio::redirect_error(asio::use_awaitable, ec));
        if (ec || count == 0) {
            co_return std::string{};
        }
        co_return std::string(buffer.data(), count);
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
            std::lock_guard lock(mutex_);
            target = pid_;
            if (target <= 0) {
                return exitCode_;
            }
        }
        int status = 0;
        for (int attempt = 0; attempt < 20; ++attempt) {
            const pid_t res = ::waitpid(target, &status, WNOHANG);
            if (res == target) {
                std::lock_guard lock(mutex_);
                if (pid_ == target) {
                    pid_ = -1;
                    exitCode_ = WIFEXITED(status) ? static_cast<std::uint32_t>(WEXITSTATUS(status))
                                                  : (WIFSIGNALED(status) ? static_cast<std::uint32_t>(128 + WTERMSIG(status)) : 1u);
                }
                return exitCode_;
            }
            if (res < 0 && errno != EINTR) {
                std::lock_guard lock(mutex_);
                if (pid_ == target) {
                    pid_ = -1;
                }
                return exitCode_;
            }
            ::usleep(25000);
        }
        {
            std::lock_guard lock(mutex_);
            if (pid_ != target) {
                return exitCode_;
            }
            (void)::kill(-target, SIGKILL);
        }
        while (::waitpid(target, &status, 0) < 0 && errno == EINTR) {
        }
        std::lock_guard lock(mutex_);
        if (pid_ == target) {
            pid_ = -1;
            exitCode_ = WIFEXITED(status) ? static_cast<std::uint32_t>(WEXITSTATUS(status))
                                          : (WIFSIGNALED(status) ? static_cast<std::uint32_t>(128 + WTERMSIG(status)) : 1u);
        }
        return exitCode_;
    }

    void close() noexcept override {
        pid_t target = -1;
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
            target = pid_;
            pid_ = -1;
        }
        if (target > 0) {
            (void)::kill(-target, SIGHUP);
            int status = 0;
            const pid_t immediate = ::waitpid(target, &status, WNOHANG);
            if (immediate == target || (immediate < 0 && errno == ECHILD)) {
                return;
            }
            try {
                std::thread([target]() noexcept {
                    int childStatus = 0;
                    for (int attempt = 0; attempt < 10; ++attempt) {
                        const pid_t res = ::waitpid(target, &childStatus, WNOHANG);
                        if (res == target || (res < 0 && errno == ECHILD)) {
                            return;
                        }
                        ::usleep(10000);
                    }
                    (void)::kill(-target, SIGKILL);
                    while (::waitpid(target, &childStatus, 0) < 0 && errno == EINTR) {
                    }
                }).detach();
            } catch (...) {
                (void)::kill(-target, SIGKILL);
                while (::waitpid(target, &status, 0) < 0 && errno == EINTR) {
                }
            }
        }
    }

  private:
    std::mutex mutex_;
    asio::posix::stream_descriptor pty_;
    int masterFd_ = -1;
    pid_t pid_ = -1;
    std::uint32_t exitCode_ = 0;
    bool closed_ = false;
};
} // namespace

std::unique_ptr<PlatformTerminal> PlatformTerminal::spawn(ruvia::event_loop loop) {
    return std::make_unique<LinuxTerminal>(std::move(loop), resolveLoginShell(), std::vector<std::string>{"-i"});
}

TerminalDiagnostic checkLocalTerminal() {
    ruvia::blocking_pool pool({.thread_count_ = 1, .queue_capacity_ = 4});
    ruvia::event_loop_pool loopPool({.loop_count_ = 1, .queue_capacity_ = 16, .blocking_pool_ = &pool});
    auto loop = loopPool.next_loop();
    LinuxTerminal terminal(loop, "/bin/sh", {"-c", "echo ULTRATERIMAL_CONPTY_OK"});
    terminal.resize(100, 30);
    std::string output;
    loopPool.start();
    std::promise<void> done;
    auto doneFuture = done.get_future();
    asio::co_spawn(
        loop.executor(),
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
        terminal.close();
        doneFuture.wait();
    }
    const std::uint32_t exitCode = terminal.waitExit();
    terminal.close();
    loopPool.request_stop();
    loopPool.join();
    pool.join();
    return {exitCode, output.find("ULTRATERIMAL_CONPTY_OK") != std::string::npos};
}
} // namespace ultraterimal::agent
