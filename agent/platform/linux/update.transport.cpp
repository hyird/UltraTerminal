#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <fstream>
#include <stdexcept>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <system_error>
#include <unistd.h>

#include "config/version.config.h"
#include "platform/linux/posix.transport.h"
#include "platform/platform.transport.h"

namespace ultraterimal::agent {
namespace {
void writeResult(const std::filesystem::path& root, std::uint32_t code) {
    const auto temp = root / ".update/result.tmp";
    std::ofstream output(temp, std::ios::binary | std::ios::trunc);
    output << code;
    output.close();
    if (!output || ::rename(temp.c_str(), (root / ".update/result").c_str()) != 0) {
        throw std::runtime_error("Cannot persist update result");
    }
}
bool validTargetFilename(std::string_view name) {
    return !name.empty() && name != "." && name != ".." && name.size() <= 128 &&
           name.find('/') == std::string_view::npos && name.find('\0') == std::string_view::npos;
}

void fsyncFile(const std::filesystem::path& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        throw std::system_error(errno, std::system_category(), "open staged agent for fsync");
    }
    int rc = 0;
    do {
        rc = ::fsync(fd);
    } while (rc != 0 && errno == EINTR);
    const int savedErrno = errno;
    ::close(fd);
    if (rc != 0) {
        throw std::system_error(savedErrno, std::system_category(), "fsync staged agent");
    }
}
} // namespace

bool launchAgentUpdate(const std::filesystem::path& executable, const wire::AgentUpdate& update) {
    if (::geteuid() != 0 || !protocol::newerUpdate(update, kAgentVersion)) {
        return false;
    }
    const auto root = executable.parent_path();
    const auto dir = root / ".update";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    struct stat st{};
    if (::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        return false;
    }
    (void)::chmod(dir.c_str(), 0700);
    const auto helper = dir / "updater";
    std::filesystem::copy_file(executable, helper, std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
        return false;
    }
    (void)::chmod(helper.c_str(), 0755);
    const std::string targetName = executable.filename().string();
    if (validTargetFilename(targetName)) {
        std::ofstream nameOut(dir / "target_name", std::ios::binary | std::ios::trunc);
        nameOut.write(targetName.data(), static_cast<std::streamsize>(targetName.size()));
    }
    std::ofstream request(dir / "request", std::ios::binary | std::ios::trunc);
    if (!update.SerializeToOstream(&request)) {
        return false;
    }
    request.close();
    if (!request) {
        return false;
    }

    const std::string helperStr = helper.string();
    const pid_t pid = ::fork();
    if (pid < 0) {
        return false;
    }
    if (pid == 0) {
        sigset_t empty{};
        sigemptyset(&empty);
        (void)::sigprocmask(SIG_SETMASK, &empty, nullptr);
        ::setsid();
        const pid_t grandchild = ::fork();
        if (grandchild < 0) {
            ::_exit(126);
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
        char* const argv[] = {const_cast<char*>(helperStr.c_str()), const_cast<char*>("--apply-update"), nullptr};
        ::execv(helperStr.c_str(), argv);
        ::_exit(127);
    }
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

struct PlatformAgentUpdate::State {
    std::filesystem::path directory = agentExecutablePath().parent_path();
    UniqueFd lockFd;
    wire::AgentUpdate request;

    State() {
        if (::geteuid() != 0 || directory.filename() != ".update") {
            throw std::runtime_error("Update process unavailable");
        }
        const auto lockPath = directory / "lock";
        lockFd.reset(::open(lockPath.c_str(), O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (!lockFd || ::flock(lockFd.get(), LOCK_EX | LOCK_NB) != 0) {
            lockFd.reset();
            throw std::runtime_error("Another update is already running");
        }
        std::ifstream input(directory / "request", std::ios::binary);
        std::string bytes(1025, '\0');
        input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        bytes.resize(static_cast<std::size_t>(input.gcount()));
        if (bytes.size() > 1024 || !request.ParseFromString(bytes) || !protocol::newerUpdate(request, kAgentVersion)) {
            throw std::runtime_error("Invalid update request");
        }
    }
    ~State() {
        if (lockFd) {
            ::flock(lockFd.get(), LOCK_UN);
            lockFd.reset();
        }
    }
};

PlatformAgentUpdate::PlatformAgentUpdate() : state_(std::make_unique<State>()) {}
PlatformAgentUpdate::~PlatformAgentUpdate() = default;
std::filesystem::path PlatformAgentUpdate::root() const { return state_->directory.parent_path(); }
std::filesystem::path PlatformAgentUpdate::configPath() const {
    const std::filesystem::path systemConfig("/etc/ultraterimal/agent.json");
    std::error_code ignored;
    if (std::filesystem::exists(systemConfig, ignored)) {
        return systemConfig;
    }
    return root() / "agent.json";
}
std::filesystem::path PlatformAgentUpdate::stagePath() const { return state_->directory / "agent.new"; }
const wire::AgentUpdate& PlatformAgentUpdate::request() const { return state_->request; }

void PlatformAgentUpdate::failed(std::uint32_t code) noexcept {
    try {
        writeResult(root(), code);
    } catch (...) {
    }
}

int PlatformAgentUpdate::install() {
    const auto installed = root();
    const auto staged = stagePath();
    std::string targetName = "agent";
    {
        std::ifstream nameIn(state_->directory / "target_name", std::ios::binary);
        std::string stored(129, '\0');
        nameIn.read(stored.data(), static_cast<std::streamsize>(stored.size()));
        stored.resize(static_cast<std::size_t>(nameIn.gcount()));
        if (validTargetFilename(stored)) {
            targetName = std::move(stored);
        }
    }
    const auto target = installed / targetName;
    try {
        if (::chmod(staged.c_str(), 0755) != 0) {
            throw std::system_error(errno, std::system_category(), "chmod staged agent");
        }
        fsyncFile(staged);
        std::error_code ec;
        std::filesystem::copy_file(target, state_->directory / "agent.bak", std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) {
            throw std::system_error(ec, "backup existing agent binary");
        }
        if (::rename(staged.c_str(), target.c_str()) != 0) {
            throw std::system_error(errno, std::system_category(), "replace agent binary");
        }
        if (UniqueFd dirFd(::open(installed.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)); dirFd) {
            while (::fsync(dirFd.get()) != 0 && errno == EINTR) {
            }
        }
        writeResult(installed, 0);
        const char* systemctl = findSystemctlPath();
        if (!systemctl) {
            return 0;
        }
        const pid_t pid = ::fork();
        if (pid == 0) {
            sigset_t empty{};
            sigemptyset(&empty);
            (void)::sigprocmask(SIG_SETMASK, &empty, nullptr);
            ::setsid();
            const pid_t grandchild = ::fork();
            if (grandchild < 0) {
                ::_exit(126);
            }
            if (grandchild > 0) {
                ::_exit(0);
            }
            closeInheritedFds(STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO);
            sleepMilliseconds(200);
            char* const argv[] = {
                const_cast<char*>(systemctl),
                const_cast<char*>("restart"),
                const_cast<char*>("--no-block"),
                const_cast<char*>("ultraterimal-agent.service"),
                nullptr,
            };
            ::execv(systemctl, argv);
            ::_exit(127);
        }
        if (pid > 0) {
            int status = 0;
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
        }
        return 0;
    } catch (...) {
        failed(1);
        return 1;
    }
}

std::optional<std::uint32_t> takeAgentUpdateResult(const std::filesystem::path& root) {
    const auto file = root / ".update/result";
    std::ifstream input(file);
    std::uint32_t result = 0;
    if (!(input >> result)) {
        return {};
    }
    input.close();
    std::error_code ignored;
    std::filesystem::remove(file, ignored);
    return result;
}
} // namespace ultraterimal::agent
