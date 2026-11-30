#include "platform/linux/posix.transport.h"

#include <array>
#include <cerrno>
#include <cstdint>
#include <ctime>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace ultraterimal::agent {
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
    if (maxFd <= 0 || maxFd > 65536) {
        maxFd = 65536;
    }
    for (int fd = 3; fd < static_cast<int>(maxFd); ++fd) {
        if (fd != keepA && fd != keepB && fd != keepC) {
            ::close(fd);
        }
    }
}

bool relocateFdAboveStdio(int& fd) noexcept {
    if (fd < 0 || fd > STDERR_FILENO) {
        return true;
    }
    const int moved = ::fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    if (moved < 0) {
        return false;
    }
    ::close(fd);
    fd = moved;
    return true;
}

void sleepMilliseconds(unsigned milliseconds) noexcept {
    timespec req{};
    req.tv_sec = static_cast<time_t>(milliseconds / 1000u);
    req.tv_nsec = static_cast<long>((milliseconds % 1000u) * 1000000u);
    timespec rem{};
    while (::nanosleep(&req, &rem) < 0 && errno == EINTR) {
        req = rem;
    }
}

const char* findSystemctlPath() noexcept {
    if (::access("/usr/bin/systemctl", X_OK) == 0) {
        return "/usr/bin/systemctl";
    }
    if (::access("/bin/systemctl", X_OK) == 0) {
        return "/bin/systemctl";
    }
    return nullptr;
}

bool isSystemdNotifyEnv(std::string_view entry) noexcept {
    return entry.starts_with("NOTIFY_SOCKET=") ||
           entry.starts_with("WATCHDOG_PID=") ||
           entry.starts_with("WATCHDOG_USEC=") ||
           entry.starts_with("WATCHDOG_FD=");
}
} // namespace ultraterimal::agent
