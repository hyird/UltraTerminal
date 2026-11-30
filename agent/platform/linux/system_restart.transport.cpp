#include <cerrno>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <system_error>
#include <unistd.h>

#include "platform/linux/posix.transport.h"
#include "platform/platform.transport.h"

namespace ultraterimal::agent {
namespace {
constexpr std::uint64_t kMaximumLifetimeSeconds = 300;
std::mutex gRestartMutex;

bool validDeviceId(std::string_view value) noexcept {
    return value.size() == 66 && value.starts_with("d-") && protocol::validHexToken64(value.substr(2));
}

void ensureOwnedDirectory(const char* path) {
    if (::mkdir(path, 0700) != 0 && errno != EEXIST) {
        throw std::system_error(errno, std::system_category(), "Create restart state directory");
    }
    struct stat st{};
    if (::lstat(path, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid()) {
        throw std::system_error(EPERM, std::system_category(), "Untrusted restart state directory");
    }
    if (::chmod(path, 0700) != 0) {
        throw std::system_error(errno, std::system_category(), "Secure restart state directory");
    }
}

wire::WindowsRestartResult resultFor(const wire::WindowsRestartRequest& request, wire::WindowsRestartResult::Status status, std::uint32_t error = 0) {
    wire::WindowsRestartResult result;
    result.set_operation_id(request.operation_id());
    result.set_status(status);
    result.set_win32_error(error);
    return result;
}

std::uint64_t currentUnixSeconds() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

class LinuxSystemRestartPlatform final : public SystemRestartPlatform {
  public:
    bool isEligible() noexcept override { return ::geteuid() == 0; }

    bool persistOperation(std::string_view operationId) override {
        if (!protocol::validHexToken64(operationId)) {
            throw std::system_error(EINVAL, std::system_category(), "Invalid restart operation");
        }
        std::scoped_lock lock(gRestartMutex);
        ensureOwnedDirectory("/var/lib/ultraterimal");
        ensureOwnedDirectory("/var/lib/ultraterimal/restarts");
        UniqueFd dirFd(::open("/var/lib/ultraterimal/restarts", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (!dirFd) {
            throw std::system_error(errno, std::system_category(), "Open restart state directory");
        }
        const std::string opName(operationId);
        UniqueFd fd(::openat(dirFd.get(), opName.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (!fd) {
            if (errno == EEXIST) {
                return false;
            }
            throw std::system_error(errno, std::system_category(), "Persist restart operation");
        }
        constexpr char marker[] = "UTRR1";
        std::size_t written = 0;
        while (written < sizeof(marker)) {
            const ssize_t n = ::write(fd.get(), marker + written, sizeof(marker) - written);
            if (n < 0) {
                if (errno == EINTR) {
                    continue;
                }
                const int err = errno;
                fd.reset();
                (void)::unlinkat(dirFd.get(), opName.c_str(), 0);
                throw std::system_error(err, std::system_category(), "Write restart marker");
            }
            written += static_cast<std::size_t>(n);
        }
        while (::fsync(fd.get()) != 0) {
            if (errno == EINTR) {
                continue;
            }
            const int err = errno;
            fd.reset();
            (void)::unlinkat(dirFd.get(), opName.c_str(), 0);
            throw std::system_error(err, std::system_category(), "Sync restart marker");
        }
        fd.reset();
        while (::fsync(dirFd.get()) != 0 && errno == EINTR) {
        }
        return true;
    }

    std::uint32_t initiatePlannedRestart() noexcept override {
        const char* systemctl = findSystemctlPath();
        const pid_t pid = ::fork();
        if (pid < 0) {
            return static_cast<std::uint32_t>(errno);
        }
        if (pid == 0) {
            sigset_t empty{};
            sigemptyset(&empty);
            (void)::sigprocmask(SIG_SETMASK, &empty, nullptr);
            for (const int sig : {SIGINT, SIGQUIT, SIGTERM, SIGHUP, SIGPIPE, SIGCHLD}) {
                (void)::signal(sig, SIG_DFL);
            }
            ::setsid();
            const pid_t grandchild = ::fork();
            if (grandchild < 0) {
                ::_exit(127);
            }
            if (grandchild > 0) {
                ::_exit(0);
            }
            const int nullFd = ::open("/dev/null", O_RDWR | O_CLOEXEC);
            if (nullFd >= 0) {
                ::dup2(nullFd, STDIN_FILENO);
                ::dup2(nullFd, STDOUT_FILENO);
                ::dup2(nullFd, STDERR_FILENO);
                if (nullFd > STDERR_FILENO) {
                    ::close(nullFd);
                }
            }
            closeInheritedFds(STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO);
            // Brief pause lets the gateway receive the ACCEPTED acknowledgment before systemd shuts down.
            sleepMilliseconds(300);
            if (systemctl) {
                char* const argv[] = {const_cast<char*>(systemctl), const_cast<char*>("reboot"), const_cast<char*>("--no-block"), const_cast<char*>("--no-wall"), nullptr};
                ::execv(systemctl, argv);
            }
            ::sync();
            ::reboot(RB_AUTOBOOT);
            ::_exit(127);
        }
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        return 0;
    }
};
} // namespace

wire::WindowsRestartResult handleSystemRestart(std::string_view deviceId, const wire::WindowsRestartRequest& request,
                                               SystemRestartPlatform& platform, std::uint64_t nowUnixSeconds) {
    if (!protocol::validHexToken64(request.operation_id()) || !validDeviceId(deviceId) || request.device_id() != deviceId ||
        request.expires_at_unix_seconds() <= nowUnixSeconds || request.expires_at_unix_seconds() - nowUnixSeconds > kMaximumLifetimeSeconds) {
        return resultFor(request, wire::WindowsRestartResult::FAILED, EINVAL);
    }
    if (!platform.isEligible()) {
        return resultFor(request, wire::WindowsRestartResult::FAILED, EACCES);
    }
    try {
        if (!platform.persistOperation(request.operation_id())) {
            return resultFor(request, wire::WindowsRestartResult::UNKNOWN, EEXIST);
        }
    } catch (const std::system_error& error) {
        return resultFor(request, wire::WindowsRestartResult::FAILED, static_cast<std::uint32_t>(error.code().value()));
    } catch (...) {
        return resultFor(request, wire::WindowsRestartResult::FAILED, EIO);
    }
    if (request.expires_at_unix_seconds() <= currentUnixSeconds()) {
        return resultFor(request, wire::WindowsRestartResult::FAILED, ETIMEDOUT);
    }
    const auto error = platform.initiatePlannedRestart();
    if (error != 0) {
        return resultFor(request, wire::WindowsRestartResult::FAILED, error);
    }
    return resultFor(request, wire::WindowsRestartResult::ACCEPTED);
}

SystemRestartPlatform& nativeSystemRestartPlatform() {
    static LinuxSystemRestartPlatform platform;
    return platform;
}

bool canManageSystemPower() noexcept {
    return nativeSystemRestartPlatform().isEligible();
}

std::uint64_t systemBootTimeUnixSeconds() noexcept {
    static const std::uint64_t bootTime = []() -> std::uint64_t {
        std::ifstream stat("/proc/stat");
        std::string line;
        while (std::getline(stat, line)) {
            if (line.starts_with("btime ")) {
                std::istringstream iss(line.substr(6));
                std::uint64_t value = 0;
                if (iss >> value) {
                    return value;
                }
            }
        }
        return 0;
    }();
    return bootTime;
}
} // namespace ultraterimal::agent
