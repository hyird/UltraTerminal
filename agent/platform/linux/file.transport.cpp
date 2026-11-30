#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <ctime>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>
#include <vector>

#include "platform/linux/posix.transport.h"
#include "platform/platform.transport.h"
#include "platform/zip.protocol.h"

namespace ultraterimal::agent {
namespace {
std::atomic<std::uint64_t> nextUploadNonce{1};
constexpr unsigned kRenameNoReplace = 1u;

wire::FileErrorCode mapErrno(int err) noexcept {
    switch (err) {
    case 0:
        return wire::FILE_ERROR_NONE;
    case ENOENT:
        return wire::FILE_ERROR_NOT_FOUND;
    case EACCES:
    case EPERM:
    case EROFS:
        return wire::FILE_ERROR_PERMISSION_DENIED;
    case EEXIST:
        return wire::FILE_ERROR_ALREADY_EXISTS;
    case EISDIR:
        return wire::FILE_ERROR_IS_DIRECTORY;
    case ENOTDIR:
        return wire::FILE_ERROR_NOT_DIRECTORY;
    case ENAMETOOLONG:
    case EINVAL:
        return wire::FILE_ERROR_INVALID_PATH;
    default:
        return wire::FILE_ERROR_IO_FAILED;
    }
}

bool normalizePosixPath(std::string_view input, std::string& normalized, std::string& parent) {
    if (input.empty() || input.size() > protocol::kMaximumFilePathBytes || input.find('\0') != std::string_view::npos) {
        return false;
    }
    if (input.front() != '/') {
        return false;
    }
    std::vector<std::string_view> parts;
    std::size_t pos = 0;
    while (pos < input.size()) {
        while (pos < input.size() && input[pos] == '/') {
            ++pos;
        }
        if (pos >= input.size()) {
            break;
        }
        const std::size_t next = input.find('/', pos);
        const std::string_view segment = next == std::string_view::npos ? input.substr(pos) : input.substr(pos, next - pos);
        if (segment == "..") {
            if (!parts.empty()) {
                parts.pop_back();
            }
        } else if (segment != ".") {
            parts.push_back(segment);
        }
        pos = next == std::string_view::npos ? input.size() : next + 1;
    }

    if (parts.empty()) {
        normalized = "/";
        parent.clear();
        return true;
    }

    normalized.clear();
    for (const auto part : parts) {
        normalized.push_back('/');
        normalized.append(part);
    }
    if (parts.size() == 1) {
        parent = "/";
    } else {
        parent.clear();
        for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
            parent.push_back('/');
            parent.append(parts[i]);
        }
    }
    return normalized.size() <= protocol::kMaximumFilePathBytes;
}

std::string posixFilename(std::string_view normalized) {
    if (normalized == "/") {
        return "root";
    }
    const auto slash = normalized.rfind('/');
    if (slash == std::string_view::npos || slash + 1 >= normalized.size()) {
        return std::string(normalized);
    }
    return std::string(normalized.substr(slash + 1));
}

std::string posixParentDir(std::string_view normalized) {
    const auto slash = normalized.rfind('/');
    if (slash == std::string_view::npos || slash == 0) {
        return "/";
    }
    return std::string(normalized.substr(0, slash));
}

std::pair<std::uint16_t, std::uint16_t> unixSecondsToDosDateTime(std::time_t unixSeconds) {
    std::tm tm{};
    if (!::gmtime_r(&unixSeconds, &tm)) {
        return {0, 0x0021};
    }
    const int year = std::clamp(tm.tm_year + 1900, 1980, 2107) - 1980;
    const auto dosTime = static_cast<std::uint16_t>(((tm.tm_hour & 0x1F) << 11) | ((tm.tm_min & 0x3F) << 5) | ((tm.tm_sec / 2) & 0x1F));
    const auto dosDate = static_cast<std::uint16_t>((year << 9) | (((tm.tm_mon + 1) & 0x0F) << 5) | (tm.tm_mday & 0x1F));
    return {dosTime, dosDate};
}

struct PendingZipTask {
    std::shared_ptr<UniqueFd> parentDir;
    std::string entryName;
    std::string archiveName;
    bool directory = false;
    std::uint32_t depth = 0;
    std::time_t modified = 0;
};
} // namespace

wire::FileListResult listPlatformFiles(const wire::FileListRequest& request) {
    wire::FileListResult result;
    result.set_request_id(request.request_id());

    const std::string_view rawPath = request.path().empty() ? std::string_view{"/"} : std::string_view{request.path()};
    std::string normalized;
    std::string parent;
    if (!normalizePosixPath(rawPath, normalized, parent)) {
        result.set_success(false);
        result.set_error(wire::FILE_ERROR_INVALID_PATH);
        return result;
    }

    UniqueFd dirFd(::open(normalized.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!dirFd) {
        result.set_success(false);
        result.set_error(mapErrno(errno));
        return result;
    }
    const int dupFd = ::fcntl(dirFd.get(), F_DUPFD_CLOEXEC, 0);
    if (dupFd < 0) {
        result.set_success(false);
        result.set_error(mapErrno(errno));
        return result;
    }
    ScopedDir dir{::fdopendir(dupFd)};
    if (!dir.dir) {
        const int err = errno;
        ::close(dupFd);
        result.set_success(false);
        result.set_error(mapErrno(err));
        return result;
    }

    struct RawEntry {
        std::string name;
        std::string sortKey;
        bool directory = false;
        std::uint64_t size = 0;
        std::int64_t modified = 0;
    };
    std::vector<RawEntry> entries;
    while (true) {
        errno = 0;
        dirent* ent = ::readdir(dir.dir);
        if (!ent) {
            if (errno != 0) {
                result.set_success(false);
                result.set_error(mapErrno(errno));
                return result;
            }
            break;
        }
        const std::string_view nameView(ent->d_name);
        if (nameView == "." || nameView == ".." || nameView.empty() || nameView.size() > 512 || !validUtf8(nameView)) {
            continue;
        }
        struct stat st{};
        if (::fstatat(dirFd.get(), ent->d_name, &st, 0) != 0 &&
            ::fstatat(dirFd.get(), ent->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            continue;
        }
        RawEntry item;
        item.name = std::string(nameView);
        item.sortKey = item.name;
        std::transform(item.sortKey.begin(), item.sortKey.end(), item.sortKey.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        item.directory = S_ISDIR(st.st_mode);
        if (!item.directory && S_ISREG(st.st_mode) && st.st_size > 0) {
            item.size = static_cast<std::uint64_t>(st.st_size);
        }
        item.modified = static_cast<std::int64_t>(st.st_mtime);
        entries.push_back(std::move(item));
        if (entries.size() >= protocol::kMaximumFileListEntries * 4) {
            result.set_truncated(true);
            break;
        }
    }

    std::sort(entries.begin(), entries.end(), [](const RawEntry& a, const RawEntry& b) {
        if (a.directory != b.directory) {
            return a.directory;
        }
        return a.sortKey < b.sortKey;
    });

    result.set_success(true);
    result.set_error(wire::FILE_ERROR_NONE);
    result.set_normalized_path(normalized);
    result.set_parent_path(parent);

    std::size_t estimatedBytes = normalized.size() + parent.size() + 64;
    for (const auto& item : entries) {
        const std::size_t entryBytes = item.name.size() + 36;
        if (static_cast<std::size_t>(result.entries_size()) >= protocol::kMaximumFileListEntries ||
            estimatedBytes + entryBytes > protocol::kMaximumFileListControlBytes) {
            result.set_truncated(true);
            break;
        }
        auto* out = result.add_entries();
        out->set_name(item.name);
        out->set_directory(item.directory);
        out->set_size(item.size);
        out->set_modified_unix_seconds(item.modified);
        estimatedBytes += entryBytes;
    }
    return result;
}

wire::FileStatResult statPlatformFile(const wire::FileStatRequest& request) {
    wire::FileStatResult result;
    result.set_request_id(request.request_id());
    std::string normalized;
    std::string parent;
    if (!normalizePosixPath(request.path(), normalized, parent)) {
        result.set_success(false);
        result.set_error(wire::FILE_ERROR_INVALID_PATH);
        return result;
    }
    struct stat st{};
    if (::stat(normalized.c_str(), &st) != 0) {
        if (errno == ENOENT) {
            struct stat linkSt{};
            if (::lstat(normalized.c_str(), &linkSt) == 0 && S_ISLNK(linkSt.st_mode)) {
                result.set_success(true);
                result.set_error(wire::FILE_ERROR_NONE);
                result.set_exists(true);
                result.set_directory(false);
                result.set_size(0);
                result.set_name(posixFilename(normalized));
                return result;
            }
            result.set_success(true);
            result.set_error(wire::FILE_ERROR_NONE);
            result.set_exists(false);
            result.set_name(posixFilename(normalized));
            return result;
        }
        result.set_success(false);
        result.set_error(mapErrno(errno));
        return result;
    }
    result.set_success(true);
    result.set_error(wire::FILE_ERROR_NONE);
    result.set_exists(true);
    const bool isDir = S_ISDIR(st.st_mode);
    result.set_directory(isDir);
    if (!isDir && S_ISREG(st.st_mode) && st.st_size > 0) {
        result.set_size(static_cast<std::uint64_t>(st.st_size));
    }
    result.set_name(posixFilename(normalized));
    return result;
}

struct FileDownloadStream::State {
    std::string filename;
    std::uint64_t declaredSize = 0;
    bool archiveZip = false;
    std::uint64_t bytesProduced = 0;
    bool finished = false;

    UniqueFd singleFile;

    std::deque<PendingZipTask> queue;
    StreamingZipWriter zip;
    std::uint32_t archivedEntries = 0;
    UniqueFd activeFile;
    bool activeFileEof = false;
    std::array<unsigned char, 64 * 1024> readBuffer{};
    bool centralWritten = false;

    wire::FileErrorCode beginDirectory(const PendingZipTask& task) {
        if (archivedEntries >= protocol::kMaximumArchiveFiles) {
            return wire::FILE_ERROR_LIMIT_EXCEEDED;
        }
        if (!task.parentDir || !*task.parentDir) {
            return wire::FILE_ERROR_IO_FAILED;
        }
        UniqueFd childDirFd(::openat(task.parentDir->get(), task.entryName.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (!childDirFd) {
            if (errno == ELOOP || errno == ENOTDIR) {
                return wire::FILE_ERROR_NONE;
            }
            return mapErrno(errno);
        }
        ++archivedEntries;
        const auto [dosTime, dosDate] = unixSecondsToDosDateTime(task.modified);
        const auto err = zip.writeDirectoryEntry(task.archiveName, dosTime, dosDate);
        if (err != wire::FILE_ERROR_NONE) {
            return err;
        }
        return enqueueDirectoryChildren(std::make_shared<UniqueFd>(std::move(childDirFd)), task.archiveName, task.depth);
    }

    wire::FileErrorCode beginFile(const PendingZipTask& task) {
        if (archivedEntries >= protocol::kMaximumArchiveFiles) {
            return wire::FILE_ERROR_LIMIT_EXCEEDED;
        }
        if (!task.parentDir || !*task.parentDir) {
            return wire::FILE_ERROR_IO_FAILED;
        }

        // O_NONBLOCK prevents blocking if the path raced into a FIFO before fstat verification.
        UniqueFd opened(::openat(task.parentDir->get(), task.entryName.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
        if (!opened) {
            if (errno == ELOOP) {
                return wire::FILE_ERROR_NONE;
            }
            return mapErrno(errno);
        }
        struct stat st{};
        if (::fstat(opened.get(), &st) != 0) {
            return mapErrno(errno);
        }
        if (!S_ISREG(st.st_mode)) {
            return wire::FILE_ERROR_NONE;
        }
        const int flags = ::fcntl(opened.get(), F_GETFL, 0);
        if (flags >= 0) {
            (void)::fcntl(opened.get(), F_SETFL, flags & ~O_NONBLOCK);
        }
        ++archivedEntries;
        const auto [dosTime, dosDate] = unixSecondsToDosDateTime(task.modified);
        const auto err = zip.beginFileEntry(task.archiveName, dosTime, dosDate);
        if (err != wire::FILE_ERROR_NONE) {
            return err;
        }
        activeFile = std::move(opened);
        activeFileEof = false;
        return wire::FILE_ERROR_NONE;
    }

    wire::FileErrorCode enqueueDirectoryChildren(std::shared_ptr<UniqueFd> dirFd, std::string_view archivePrefix, std::uint32_t depth) {
        if (depth >= protocol::kMaximumArchiveDepth) {
            return wire::FILE_ERROR_LIMIT_EXCEEDED;
        }
        if (!dirFd || !*dirFd) {
            return wire::FILE_ERROR_IO_FAILED;
        }
        const int dupFd = ::fcntl(dirFd->get(), F_DUPFD_CLOEXEC, 0);
        if (dupFd < 0) {
            return mapErrno(errno);
        }
        ScopedDir dir{::fdopendir(dupFd)};
        if (!dir.dir) {
            const int err = errno;
            ::close(dupFd);
            return mapErrno(err);
        }

        std::vector<PendingZipTask> children;
        while (true) {
            errno = 0;
            dirent* ent = ::readdir(dir.dir);
            if (!ent) {
                if (errno != 0) {
                    return mapErrno(errno);
                }
                break;
            }
            const std::string_view nameView(ent->d_name);
            if (nameView == "." || nameView == ".." || nameView.empty() || !validUtf8(nameView)) {
                continue;
            }
            struct stat st{};
            if (::fstatat(dirFd->get(), ent->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
                return mapErrno(errno);
            }
            // Skip symlinks, FIFOs, sockets and device nodes to prevent cycles or blocking reads.
            if (S_ISLNK(st.st_mode) || (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode))) {
                continue;
            }
            PendingZipTask child;
            child.parentDir = dirFd;
            child.entryName = std::string(nameView);
            child.archiveName = archivePrefix.empty() ? std::string(nameView) : (std::string(archivePrefix) + "/" + std::string(nameView));
            if (child.archiveName.size() > 65500u) {
                return wire::FILE_ERROR_LIMIT_EXCEEDED;
            }
            child.directory = S_ISDIR(st.st_mode);
            child.depth = depth + 1;
            child.modified = st.st_mtime;
            if (archivedEntries + queue.size() + children.size() >= protocol::kMaximumArchiveFiles) {
                return wire::FILE_ERROR_LIMIT_EXCEEDED;
            }
            children.push_back(std::move(child));
        }

        std::sort(children.begin(), children.end(), [](const PendingZipTask& a, const PendingZipTask& b) {
            return a.archiveName < b.archiveName;
        });

        for (auto it = children.rbegin(); it != children.rend(); ++it) {
            queue.push_front(std::move(*it));
        }
        return wire::FILE_ERROR_NONE;
    }

    wire::FileErrorCode advanceZip(std::size_t targetBytes) {
        while (zip.pendingBytes() < targetBytes && !finished) {
            if (activeFile) {
                if (!activeFileEof) {
                    const ssize_t readBytes = ::read(activeFile.get(), readBuffer.data(), readBuffer.size());
                    if (readBytes < 0) {
                        if (errno == EINTR) {
                            continue;
                        }
                        return mapErrno(errno);
                    }
                    if (readBytes == 0) {
                        activeFileEof = true;
                    } else {
                        const auto err = zip.feedFileBytes(std::span<const unsigned char>(readBuffer.data(), static_cast<std::size_t>(readBytes)));
                        if (err != wire::FILE_ERROR_NONE) {
                            return err;
                        }
                    }
                }
                if (activeFileEof) {
                    activeFile.reset();
                    const auto err = zip.finishFileEntry();
                    if (err != wire::FILE_ERROR_NONE) {
                        return err;
                    }
                }
                continue;
            }

            if (!queue.empty()) {
                auto nextTask = std::move(queue.front());
                queue.pop_front();
                const auto err = nextTask.directory ? beginDirectory(nextTask) : beginFile(nextTask);
                if (err != wire::FILE_ERROR_NONE) {
                    return err;
                }
                continue;
            }

            if (!centralWritten) {
                zip.finishArchive();
                centralWritten = true;
                finished = true;
            }
        }
        return wire::FILE_ERROR_NONE;
    }
};

FileDownloadStream::FileDownloadStream(std::unique_ptr<State> state) : state_(std::move(state)) {}
FileDownloadStream::~FileDownloadStream() = default;

const std::string& FileDownloadStream::filename() const noexcept { return state_->filename; }
std::uint64_t FileDownloadStream::declaredSize() const noexcept { return state_->declaredSize; }
bool FileDownloadStream::isArchiveZip() const noexcept { return state_->archiveZip; }
std::uint64_t FileDownloadStream::bytesProduced() const noexcept { return state_->bytesProduced; }

std::expected<std::unique_ptr<FileDownloadStream>, wire::FileErrorCode> FileDownloadStream::open(std::string_view utf8Path) {
    std::string normalized;
    std::string parent;
    if (!normalizePosixPath(utf8Path, normalized, parent)) {
        return std::unexpected(wire::FILE_ERROR_INVALID_PATH);
    }
    struct stat st{};
    if (::stat(normalized.c_str(), &st) != 0) {
        return std::unexpected(mapErrno(errno));
    }

    auto state = std::make_unique<State>();
    std::string leaf = posixFilename(normalized);
    if (S_ISDIR(st.st_mode)) {
        UniqueFd rootDir(::open(normalized.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (!rootDir) {
            return std::unexpected(mapErrno(errno));
        }
        const auto check = state->enqueueDirectoryChildren(std::make_shared<UniqueFd>(std::move(rootDir)), leaf, 0);
        if (check != wire::FILE_ERROR_NONE) {
            return std::unexpected(check);
        }
        state->filename = leaf + ".zip";
        state->declaredSize = 0;
        state->archiveZip = true;
        return std::unique_ptr<FileDownloadStream>(new FileDownloadStream(std::move(state)));
    }
    if (!S_ISREG(st.st_mode)) {
        return std::unexpected(wire::FILE_ERROR_PERMISSION_DENIED);
    }

    UniqueFd opened(::open(normalized.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
    if (!opened) {
        return std::unexpected(mapErrno(errno));
    }
    struct stat openedStat{};
    if (::fstat(opened.get(), &openedStat) != 0) {
        return std::unexpected(mapErrno(errno));
    }
    if (!S_ISREG(openedStat.st_mode)) {
        return std::unexpected(wire::FILE_ERROR_PERMISSION_DENIED);
    }
    const int flags = ::fcntl(opened.get(), F_GETFL, 0);
    if (flags >= 0) {
        (void)::fcntl(opened.get(), F_SETFL, flags & ~O_NONBLOCK);
    }
    state->singleFile = std::move(opened);
    state->filename = std::move(leaf);
    state->declaredSize = openedStat.st_size > 0 ? static_cast<std::uint64_t>(openedStat.st_size) : 0;
    state->archiveZip = false;
    return std::unique_ptr<FileDownloadStream>(new FileDownloadStream(std::move(state)));
}

std::expected<std::string, wire::FileErrorCode> FileDownloadStream::readChunk(std::size_t maxBytes) {
    if (maxBytes == 0 || maxBytes > protocol::kFileTransferChunkBytes) {
        maxBytes = protocol::kFileTransferChunkBytes;
    }
    if (!state_->archiveZip) {
        if (state_->finished || !state_->singleFile) {
            return std::string{};
        }
        wire::FileErrorCode readError = wire::FILE_ERROR_NONE;
        std::size_t bytesRead = 0;
        std::string chunk;
        chunk.resize_and_overwrite(maxBytes, [&](char* dst, std::size_t n) noexcept -> std::size_t {
            ssize_t count = -1;
            do {
                count = ::read(state_->singleFile.get(), dst, n);
            } while (count < 0 && errno == EINTR);
            if (count < 0) {
                readError = mapErrno(errno);
                return 0;
            }
            bytesRead = static_cast<std::size_t>(count);
            return bytesRead;
        });
        if (readError != wire::FILE_ERROR_NONE) {
            return std::unexpected(readError);
        }
        if (bytesRead == 0) {
            state_->finished = true;
            state_->singleFile.reset();
        } else {
            state_->bytesProduced += bytesRead;
        }
        return chunk;
    }

    const auto err = state_->advanceZip(maxBytes);
    if (err != wire::FILE_ERROR_NONE) {
        return std::unexpected(err);
    }
    std::string chunk = state_->zip.takeChunk(maxBytes);
    state_->bytesProduced += chunk.size();
    return chunk;
}

struct FileUploadSink::State {
    UniqueFd parentDir;
    std::string targetName;
    std::string tempName;
    std::string filename;
    bool overwrite = false;
    bool committed = false;
    std::uint64_t bytesWritten = 0;
    UniqueFd file;

    ~State() {
        file.reset();
        if (!committed && parentDir && !tempName.empty()) {
            (void)::unlinkat(parentDir.get(), tempName.c_str(), 0);
        }
    }
};

FileUploadSink::FileUploadSink(std::unique_ptr<State> state) : state_(std::move(state)) {}
FileUploadSink::~FileUploadSink() = default;

const std::string& FileUploadSink::filename() const noexcept { return state_->filename; }
std::uint64_t FileUploadSink::bytesWritten() const noexcept { return state_->bytesWritten; }

std::expected<std::unique_ptr<FileUploadSink>, wire::FileErrorCode> FileUploadSink::open(std::string_view utf8Path, bool overwrite) {
    std::string normalized;
    std::string parent;
    if (!normalizePosixPath(utf8Path, normalized, parent)) {
        return std::unexpected(wire::FILE_ERROR_INVALID_PATH);
    }
    if (normalized == "/") {
        return std::unexpected(wire::FILE_ERROR_IS_DIRECTORY);
    }

    const std::string parentDirPath = posixParentDir(normalized);
    const std::string leaf = posixFilename(normalized);
    UniqueFd parentDir(::open(parentDirPath.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!parentDir) {
        return std::unexpected(mapErrno(errno));
    }

    mode_t createMode = 0644;
    struct stat targetStat{};
    if (::fstatat(parentDir.get(), leaf.c_str(), &targetStat, AT_SYMLINK_NOFOLLOW) == 0) {
        if (S_ISDIR(targetStat.st_mode)) {
            return std::unexpected(wire::FILE_ERROR_IS_DIRECTORY);
        }
        if (!overwrite) {
            return std::unexpected(wire::FILE_ERROR_ALREADY_EXISTS);
        }
        if (S_ISREG(targetStat.st_mode)) {
            createMode = targetStat.st_mode & 0777;
        }
    } else if (errno != ENOENT) {
        return std::unexpected(mapErrno(errno));
    }

    const auto nonce = nextUploadNonce.fetch_add(1, std::memory_order_relaxed);
    const std::string tempName = ".utpart." + std::to_string(::getpid()) + "." + std::to_string(nonce);
    UniqueFd file(::openat(parentDir.get(), tempName.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, createMode));
    if (!file) {
        return std::unexpected(mapErrno(errno));
    }

    auto state = std::make_unique<State>();
    state->parentDir = std::move(parentDir);
    state->targetName = leaf;
    state->tempName = tempName;
    state->filename = leaf;
    state->overwrite = overwrite;
    state->file = std::move(file);
    return std::unique_ptr<FileUploadSink>(new FileUploadSink(std::move(state)));
}

wire::FileErrorCode FileUploadSink::writeChunk(std::string_view data) {
    if (!state_->file) {
        return wire::FILE_ERROR_IO_FAILED;
    }
    std::size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t written = ::write(state_->file.get(), data.data() + offset, data.size() - offset);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return mapErrno(errno);
        }
        if (written == 0) {
            return wire::FILE_ERROR_IO_FAILED;
        }
        offset += static_cast<std::size_t>(written);
        state_->bytesWritten += static_cast<std::uint64_t>(written);
    }
    return wire::FILE_ERROR_NONE;
}

wire::FileErrorCode FileUploadSink::commit() {
    if (!state_->file || !state_->parentDir) {
        return wire::FILE_ERROR_IO_FAILED;
    }
    int syncRc = -1;
    do {
        syncRc = ::fsync(state_->file.get());
    } while (syncRc < 0 && errno == EINTR);
    if (syncRc != 0) {
        return mapErrno(errno);
    }
    state_->file.reset();
    if (state_->overwrite) {
        if (::renameat(state_->parentDir.get(), state_->tempName.c_str(), state_->parentDir.get(), state_->targetName.c_str()) != 0) {
            return mapErrno(errno);
        }
    } else {
        const long renameRc = ::syscall(SYS_renameat2, state_->parentDir.get(), state_->tempName.c_str(), state_->parentDir.get(), state_->targetName.c_str(), kRenameNoReplace);
        if (renameRc != 0) {
            if (errno == ENOSYS || errno == EINVAL || errno == EOPNOTSUPP) {
                if (::linkat(state_->parentDir.get(), state_->tempName.c_str(), state_->parentDir.get(), state_->targetName.c_str(), 0) == 0) {
                    (void)::unlinkat(state_->parentDir.get(), state_->tempName.c_str(), 0);
                } else if (errno == EPERM || errno == EOPNOTSUPP) {
                    struct stat targetStat{};
                    if (::fstatat(state_->parentDir.get(), state_->targetName.c_str(), &targetStat, AT_SYMLINK_NOFOLLOW) == 0) {
                        return wire::FILE_ERROR_ALREADY_EXISTS;
                    }
                    if (::renameat(state_->parentDir.get(), state_->tempName.c_str(), state_->parentDir.get(), state_->targetName.c_str()) != 0) {
                        return mapErrno(errno);
                    }
                } else {
                    return mapErrno(errno);
                }
            } else {
                return mapErrno(errno);
            }
        }
    }
    while (::fsync(state_->parentDir.get()) < 0 && errno == EINTR) {
    }
    state_->committed = true;
    return wire::FILE_ERROR_NONE;
}
} // namespace ultraterimal::agent
