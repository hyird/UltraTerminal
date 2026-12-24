#pragma once
#include <dirent.h>
#include <filesystem>
#include <string_view>
#include <unistd.h>
#include <utility>

namespace ultraterimal::agent {
class UniqueFd {
  public:
    UniqueFd() = default;
    explicit UniqueFd(int fd) noexcept : fd_(fd) {}
    ~UniqueFd() { reset(); }
    UniqueFd(const UniqueFd&) = delete;
    UniqueFd& operator=(const UniqueFd&) = delete;
    UniqueFd(UniqueFd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    UniqueFd& operator=(UniqueFd&& other) noexcept {
        if (this != &other) {
            reset();
            fd_ = std::exchange(other.fd_, -1);
        }
        return *this;
    }

    int get() const noexcept { return fd_; }
    explicit operator bool() const noexcept { return fd_ >= 0; }

    void reset(int fd = -1) noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = fd;
    }

    int release() noexcept { return std::exchange(fd_, -1); }

  private:
    int fd_ = -1;
};

struct ScopedDir {
    DIR* dir = nullptr;
    ~ScopedDir() {
        if (dir) {
            ::closedir(dir);
        }
    }
};

// Async-signal-safe post-fork FD cleanup using raw getdents64 on /proc/self/fd.
void closeInheritedFds(int keepA = -1, int keepB = -1, int keepC = -1) noexcept;

// Async-signal-safe post-fork helper ensuring fd is > STDERR_FILENO before dup2.
bool relocateFdAboveStdio(int& fd) noexcept;

void sleepMilliseconds(unsigned milliseconds) noexcept;
const char* findSystemctlPath() noexcept;
bool launchUpdateUnit(const std::filesystem::path& executable);
bool serviceUsesImage(const std::filesystem::path& executable);
bool restartAgentService();
bool isSystemdNotifyEnv(std::string_view entry) noexcept;
} // namespace ultraterimal::agent
