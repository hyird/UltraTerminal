#include <cerrno>
#include <fcntl.h>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

#include "config/version.config.h"
#include "platform/linux/posix.transport.h"
#include "platform/platform.transport.h"
#include "platform/update_package.transport.h"

namespace ultraterimal::agent {
namespace {
void syncFile(int fd) {
    while (::fsync(fd) != 0) {
        if (errno != EINTR) {
            throw std::system_error(errno, std::generic_category(), "Sync Agent update");
        }
    }
}

void syncDirectories(const std::filesystem::path& directory) {
    for (const auto& path : {directory, directory.parent_path()}) {
        UniqueFd fd(::open(path.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
        if (!fd) {
            throw std::system_error(errno, std::generic_category(), "Open Agent update directory");
        }
        syncFile(fd.get());
    }
}
} // namespace

bool launchAgentUpdate(const std::filesystem::path& executable, const wire::AgentUpdate& update) {
    return ::geteuid() == 0 && protocol::validHexToken64(update.operation_id()) && protocol::newerUpdate(update, kAgentVersion) && launchUpdateUnit(executable);
}

struct PlatformAgentUpdate::State {
    // Linux keeps this process's old executable mapped across atomic rename.
    // Capture its real path now; /proc/self/exe will later say "(deleted)".
    std::filesystem::path target = agentExecutablePath();
    std::filesystem::path directory = target.parent_path() / ".update";
    UniqueFd lock;

    State() {
        if (::geteuid() != 0) {
            throw std::runtime_error("Update process unavailable");
        }
        lock.reset(::open((directory / "lock").c_str(), O_WRONLY | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600));
        if (!lock || ::flock(lock.get(), LOCK_EX | LOCK_NB) != 0) {
            throw std::runtime_error("Cannot acquire update lock");
        }
    }
};

PlatformAgentUpdate::PlatformAgentUpdate() : state_(std::make_unique<State>()) {}
PlatformAgentUpdate::~PlatformAgentUpdate() = default;
const std::filesystem::path& PlatformAgentUpdate::directory() const { return state_->directory; }

std::uint32_t PlatformAgentUpdate::install(const wire::AgentUpdate& request) {
    const auto staged = updatePackagePath(directory());
    const auto& target = state_->target;
    if (!matchesUpdatePackage(staged, request)) {
        return 13;
    }
    if (!serviceUsesImage(target)) {
        return 1;
    }
    UniqueFd image(::open(staged.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    struct stat info{};
    if (!image || ::fstat(image.get(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != ::geteuid() || info.st_nlink != 1 || ::fchmod(image.get(), 0755) != 0) {
        return 1;
    }
    syncFile(image.get());
    const auto backup = directory() / "agent.bak";
    if (::unlink(backup.c_str()) != 0 && errno != ENOENT) {
        return 1;
    }
    // Both paths are on the same filesystem. Preserve the exact working inode
    // before replacing its name, including its mode, xattrs and capabilities.
    std::filesystem::create_hard_link(target, backup);
    syncDirectories(directory());
    std::filesystem::rename(staged, target);
    try {
        syncDirectories(directory());
        if (restartAgentService() && serviceUsesImage(target)) {
            return 0;
        }
    } catch (const std::exception&) {
        // Once the name changed, all activation failures require rollback.
    }
    std::filesystem::rename(backup, target);
    try {
        syncDirectories(directory());
    } catch (const std::system_error&) {
        // A failed durability barrier must not prevent recovery of the service.
    }
    (void)restartAgentService();
    return 1;
}
} // namespace ultraterimal::agent
