#include "update_journal.transport.h"

#include <array>
#include <charconv>
#include <chrono>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <system_error>

#ifdef _WIN32
#include "platform/windows/handle.types.h"
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "platform/linux/posix.transport.h"
#include "platform/platform.transport.h"
#endif

#include "config/version.config.h"
#include "platform/update_package.transport.h"

namespace ultraterimal::agent {
namespace {
using Result = wire::AgentUpdateResult;
constexpr std::string_view kResultPrefix = "result-";
constexpr std::size_t kMaxRecordBytes = 1024;

std::filesystem::path resultPath(const std::filesystem::path& directory, std::string_view id) {
    if (!protocol::validHexToken64(id)) {
        throw std::invalid_argument("Invalid update operation ID");
    }
    return directory / ("result-" + std::string(id));
}

bool trustedDirectory(const std::filesystem::path& directory) {
#ifdef _WIN32
    const auto attributes = GetFileAttributesW(directory.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT);
#else
    struct stat info{};
    return ::lstat(directory.c_str(), &info) == 0 && S_ISDIR(info.st_mode) && info.st_uid == ::geteuid() &&
           (info.st_mode & S_IRWXU) == S_IRWXU && !(info.st_mode & (S_IWGRP | S_IWOTH));
#endif
}

#ifndef _WIN32
void syncDirectory(const std::filesystem::path& directory) {
    UniqueFd parent(::open(directory.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC));
    if (!parent || ::fsync(parent.get()) != 0) {
        throw std::system_error(errno, std::generic_category(), "Sync update record");
    }
}
#endif

// Install without replacing an existing reservation or unacknowledged result.
// A crash can leave a temporary file, never a partially readable record.
void publish(const std::filesystem::path& path, const std::string& bytes) {
    if (bytes.empty() || bytes.size() > kMaxRecordBytes) {
        throw std::runtime_error("Invalid update record length");
    }
#ifdef _WIN32
    auto temporary = path;
    temporary += L".tmp-" + std::to_wstring(GetCurrentProcessId());
    UniqueHandle output(CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    DWORD written = 0;
    const auto size = static_cast<DWORD>(bytes.size());
    const bool complete = output && WriteFile(output.get(), bytes.data(), size, &written, nullptr) && written == size && FlushFileBuffers(output.get());
    output.reset();
    if (!complete || !MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temporary.c_str());
        throw std::runtime_error("Cannot publish update record");
    }
#else
    auto temporary = path.string() + ".tmp-XXXXXX";
    UniqueFd output(::mkostemp(temporary.data(), O_CLOEXEC));
    if (!output) {
        throw std::system_error(errno, std::generic_category(), "Create update record");
    }
    const bool complete = ::write(output.get(), bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()) &&
                          ::fsync(output.get()) == 0 && ::link(temporary.c_str(), path.c_str()) == 0;
    const auto error = errno;
    ::unlink(temporary.c_str());
    if (!complete) {
        throw std::system_error(error, std::generic_category(), "Publish update record");
    }
    syncDirectory(path.parent_path());
#endif
}

template <typename Message>
std::optional<Message> readRecord(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    std::array<char, kMaxRecordBytes + 1> bytes;
    input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    auto record = protocol::parseBoundedProto<Message>({bytes.data(), static_cast<std::size_t>(input.gcount())}, kMaxRecordBytes);
    if (input.bad() || !record || !protocol::validHexToken64(record->operation_id())) {
        return {};
    }
    return std::move(*record);
}

Result readResult(const std::filesystem::path& path, std::string_view id) {
    auto result = readRecord<Result>(path);
    if (!result || result->operation_id() != id ||
        (result->status() != Result::COMPLETED && result->status() != Result::FAILED && result->status() != Result::BUSY) ||
        (result->status() == Result::COMPLETED && result->exit_code() != 0 && result->exit_code() != 3010) ||
        (result->status() == Result::BUSY && result->exit_code() != 0)) {
        throw std::runtime_error("Invalid update outcome");
    }
    return std::move(*result);
}

Result writeResult(const std::filesystem::path& directory, std::string_view id, Result::Status status, std::uint32_t code) {
    Result result;
    result.set_operation_id(id.data(), id.size());
    result.set_status(status);
    result.set_exit_code(code);
    publish(resultPath(directory, id), result.SerializeAsString());
    return result;
}

bool updaterRunning(const std::filesystem::path& directory) {
#ifdef _WIN32
    (void)directory;
    UniqueHandle mutex(OpenMutexW(SYNCHRONIZE, FALSE, L"Global\\UltraterimalAgentUpdate"));
    return mutex || GetLastError() != ERROR_FILE_NOT_FOUND;
#else
    UniqueFd lock(::open((directory / "lock").c_str(), O_WRONLY | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600));
    return !lock || ::flock(lock.get(), LOCK_EX | LOCK_NB) != 0;
#endif
}

bool trustedLegacyFile(const std::filesystem::path& path) {
#ifdef _WIN32
    const auto attributes = GetFileAttributesW(path.c_str());
    std::error_code error;
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
           std::filesystem::hard_link_count(path, error) == 1;
#else
    struct stat info{};
    return ::lstat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode) && info.st_nlink == 1 &&
           info.st_uid == ::geteuid() && !(info.st_mode & (S_IWGRP | S_IWOTH));
#endif
}

std::optional<wire::AgentUpdate> legacyRequest(const std::filesystem::path& directory) {
    const auto path = directory / "request";
    if (!trustedLegacyFile(path)) {
        return {};
    }
    // Older protobuf writers preserved operation_id as an unknown field.
    // Never infer it from an incoming command or a new reservation.
    auto request = readRecord<wire::AgentUpdate>(path);
    if (!request || !protocol::validUpdate(*request)) {
        return {};
    }
    return request;
}

std::optional<std::uint32_t> legacyExitCode(const std::filesystem::path& directory) {
    const auto path = directory / "result";
    if (!trustedLegacyFile(path)) {
        return {};
    }
    // The old launcher truncated request without first clearing result.
    std::error_code error;
    const auto requested = std::filesystem::last_write_time(directory / "request", error);
    if (error) {
        return {};
    }
    const auto finished = std::filesystem::last_write_time(path, error);
    if (error || finished <= requested) {
        return {};
    }
    std::ifstream input(path, std::ios::binary);
    std::array<char, std::numeric_limits<std::uint32_t>::digits10 + 2> bytes;
    input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (input.bad() || !input.eof() || !input.gcount() || (input.gcount() > 1 && bytes.front() == '0')) {
        return {};
    }
    std::uint32_t code = 0;
    const auto end = bytes.data() + input.gcount();
    const auto parsed = std::from_chars(bytes.data(), end, code);
    if (parsed.ec != std::errc{} || parsed.ptr != end) {
        return {};
    }
    return code;
}

void migrateLegacy(const std::filesystem::path& directory, UpdateJournal::Pending& outbox) {
    const auto request = legacyRequest(directory);
    if (!request) {
        return;
    }
    // MSI can start the service before publishing its final exit code. Both
    // old updaters hold their lock until even the last failure write is done.
    if (updaterRunning(directory)) {
        outbox.running = true;
        return;
    }
    const auto code = legacyExitCode(directory);
    if (!code) {
        return;
    }
#ifdef _WIN32
    const bool completed = *code == ERROR_SUCCESS || *code == ERROR_SUCCESS_REBOOT_REQUIRED;
#else
    const bool completed = *code == 0;
#endif
    if (completed) {
        if (request->version() != kAgentVersion) {
            return;
        }
#ifdef _WIN32
        const auto package = updatePackagePath(directory);
        if (!trustedLegacyFile(package) || !matchesUpdatePackage(package, *request)) {
            return;
        }
#else
        try {
            if (!matchesUpdatePackage(agentExecutablePath(), *request)) {
                return;
            }
        } catch (const std::filesystem::filesystem_error&) {
            return;
        }
#endif
    }
    outbox.results.push_back(writeResult(directory, request->operation_id(), completed ? Result::COMPLETED : Result::FAILED, *code));
}
} // namespace

std::optional<wire::AgentUpdate> UpdateJournal::operation() const {
    const auto path = directory_ / "operation";
    if (!std::filesystem::exists(path)) {
        return {};
    }
    auto request = readRecord<wire::AgentUpdate>(path);
    if (!request || !protocol::validUpdate(*request)) {
        throw std::runtime_error("Invalid update reservation");
    }
    return request;
}

std::optional<wire::AgentUpdate> UpdateJournal::launchRequest() const {
    if (!trustedDirectory(directory_)) {
        return {};
    }
    auto request = operation();
    if (request && std::filesystem::exists(resultPath(directory_, request->operation_id()))) {
        return {};
    }
    return request;
}

bool UpdateJournal::reserve(const wire::AgentUpdate& request) const {
    if (!protocol::validHexToken64(request.operation_id()) || !protocol::validUpdate(request)) {
        throw std::invalid_argument("Invalid update request");
    }
#ifdef _WIN32
    std::filesystem::create_directory(directory_);
#else
    if (::mkdir(directory_.c_str(), 0700) != 0 && errno != EEXIST) {
        throw std::system_error(errno, std::generic_category(), "Create updater directory");
    }
#endif
    if (!trustedDirectory(directory_)) {
        throw std::runtime_error("Invalid updater directory");
    }
#ifndef _WIN32
    if (::chmod(directory_.c_str(), 0700) != 0) {
        throw std::system_error(errno, std::generic_category(), "Protect updater directory");
    }
#endif
    const auto& id = request.operation_id();
    const auto active = operation();
    const auto outbox = pending();
    if ((active && active->operation_id() == id) || std::filesystem::exists(resultPath(directory_, id))) {
        return false;
    }
    if (active || outbox.running || !outbox.results.empty() || updaterRunning(directory_)) {
        // An unrelated BUSY may be ahead of the legacy outcome in the outbox.
        // A replay must not occupy that outcome's ID while it is waiting.
        if (const auto legacy = legacyRequest(directory_); legacy && legacy->operation_id() == id) {
            return false;
        }
        // Leave room for the running updater's terminal outcome.
        if (outbox.results.size() + (outbox.running ? 1 : 0) >= kCapacity) {
            throw std::length_error("Update outcome capacity reached");
        }
        writeResult(directory_, id, Result::BUSY, 0);
        return false;
    }
    publish(directory_ / "operation", request.SerializeAsString());
    return true;
}

void UpdateJournal::finish(std::string_view operationId, std::uint32_t code) const {
    const auto active = operation();
    if (!active || active->operation_id() != operationId) {
        throw std::runtime_error("Update reservation changed");
    }
    writeResult(directory_, operationId, code == 0 || code == 3010 ? Result::COMPLETED : Result::FAILED, code);
}

UpdateJournal::Pending UpdateJournal::pending() const {
    Pending outbox;
    if (!trustedDirectory(directory_)) {
        return outbox;
    }
    const auto active = operation();
    if (active && !std::filesystem::exists(resultPath(directory_, active->operation_id()))) {
        const auto age = std::filesystem::file_time_type::clock::now() - std::filesystem::last_write_time(directory_ / "operation");
        if (age >= std::chrono::minutes(20) && !updaterRunning(directory_)) {
            finish(active->operation_id(), 1);
        } else {
            outbox.running = true;
        }
    }
    for (const auto& entry : std::filesystem::directory_iterator(directory_)) {
        const auto name = entry.path().filename().string();
        if (!name.starts_with(kResultPrefix) || name.size() != kResultPrefix.size() + 64) {
            continue;
        }
        if (outbox.results.size() == kCapacity) {
            throw std::runtime_error("Too many update outcomes");
        }
        outbox.results.push_back(readResult(entry.path(), std::string_view(name).substr(kResultPrefix.size())));
    }
    if (!active && outbox.results.empty()) {
        migrateLegacy(directory_, outbox);
    }
    return outbox;
}

bool UpdateJournal::acknowledge(std::string_view operationId) const {
    const auto result = resultPath(directory_, operationId);
    if (!trustedDirectory(directory_) || !std::filesystem::exists(result)) {
        return false;
    }
    const auto outcome = readResult(result, operationId);
    // Until ACK the legacy pair is the recovery source. Retire the matching
    // request before removing the durable outcome so it cannot be re-imported.
    if (const auto legacy = legacyRequest(directory_); legacy && legacy->operation_id() == operationId) {
        std::error_code error;
        if (outcome.status() != Result::BUSY && legacyExitCode(directory_) == outcome.exit_code()) {
            std::filesystem::remove(directory_ / "result", error);
            if (error) {
                return false;
            }
        }
        std::filesystem::remove(directory_ / "request", error);
        if (error) {
            return false;
        }
#ifndef _WIN32
        syncDirectory(directory_);
#endif
    }
    // Remove the reservation first: a crash between removals must leave a
    // replayable outcome, not a running operation without its result.
    if (const auto active = operation(); active && active->operation_id() == operationId) {
        std::filesystem::remove(directory_ / "operation");
    }
    return std::filesystem::remove(result);
}
} // namespace ultraterimal::agent
