#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <tl/expected.hpp>

#include "ultraterimal/protocol/message.protocol.h"

namespace ultraterimal::protocol {
inline constexpr std::size_t kFileTransferChunkBytes = 64 * 1024;
inline constexpr std::size_t kMaximumFileTransferFrameBytes = kFileTransferChunkBytes + 4096;
inline constexpr std::size_t kMaximumFilePathBytes = 4096;
inline constexpr std::size_t kMaximumFileListNameBytes = 512;
inline constexpr std::size_t kMaximumFileListEntries = 2000;
inline constexpr std::size_t kMaximumFileListControlBytes = 52 * 1024;
inline constexpr std::uint32_t kMaximumArchiveFiles = 100000;
inline constexpr std::uint32_t kMaximumArchiveDepth = 64;
inline constexpr std::uint64_t kMaximumArchiveBytes = 16ULL * 1024 * 1024 * 1024;

inline bool validTransferId(std::string_view value) noexcept {
    return validHexToken64(value);
}

inline bool validFilePathText(std::string_view value, bool allowEmpty) noexcept {
    if (value.empty()) {
        return allowEmpty;
    }
    return value.size() <= kMaximumFilePathBytes && value.find('\0') == std::string_view::npos;
}

bool validUtf8(std::string_view text) noexcept;

inline bool validFileListName(std::string_view name) noexcept {
    return !name.empty() && name.size() <= kMaximumFileListNameBytes && name != "." && name != ".." &&
           name.find('/') == std::string_view::npos && name.find('\0') == std::string_view::npos && validUtf8(name);
}

inline bool validFileListCursor(std::string_view cursor) noexcept {
    return cursor.empty() || ((cursor.starts_with("d:") || cursor.starts_with("f:")) && validFileListName(cursor.substr(2)));
}

struct FileListKey {
    bool directory;
    std::string_view name;

    friend bool operator<(FileListKey left, FileListKey right) noexcept {
        if (left.directory != right.directory) {
            return left.directory;
        }
        const auto fold = [](unsigned char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; };
        for (std::size_t i = 0; i < left.name.size() && i < right.name.size(); ++i) {
            const auto a = fold(left.name[i]);
            const auto b = fold(right.name[i]);
            if (a != b) {
                return a < b;
            }
        }
        return left.name.size() != right.name.size() ? left.name.size() < right.name.size() : left.name < right.name;
    }
};

inline FileListKey fileListKey(const wire::FileEntry& entry) noexcept {
    return {entry.directory(), entry.name()};
}

// A validated cursor is a sort key, never a path. The empty key precedes every entry.
inline FileListKey fileListCursorKey(std::string_view cursor) noexcept {
    return cursor.empty() ? FileListKey{true, {}} : FileListKey{cursor.front() == 'd', cursor.substr(2)};
}

inline std::string_view fileErrorCodeName(wire::FileErrorCode code) noexcept {
    switch (code) {
    case wire::FILE_ERROR_NONE:
        return "none";
    case wire::FILE_ERROR_INVALID_PATH:
        return "invalid_path";
    case wire::FILE_ERROR_NOT_FOUND:
        return "not_found";
    case wire::FILE_ERROR_PERMISSION_DENIED:
        return "permission_denied";
    case wire::FILE_ERROR_FILE_LOCKED:
        return "file_locked";
    case wire::FILE_ERROR_ALREADY_EXISTS:
        return "already_exists";
    case wire::FILE_ERROR_IS_DIRECTORY:
        return "is_directory";
    case wire::FILE_ERROR_NOT_DIRECTORY:
        return "not_directory";
    case wire::FILE_ERROR_LIMIT_EXCEEDED:
        return "limit_exceeded";
    case wire::FILE_ERROR_BUSY:
        return "file_busy";
    case wire::FILE_ERROR_IO_FAILED:
        return "io_failed";
    case wire::FILE_ERROR_CANCELLED:
        return "cancelled";
    default:
        return "io_failed";
    }
}

inline tl::expected<wire::FileTransferFrame, MessageError> decodeFileTransferFrame(std::string_view bytes) {
    auto parsed = parseBoundedProto<wire::FileTransferFrame>(bytes, kMaximumFileTransferFrameBytes, true);
    if (!parsed) {
        return tl::unexpected(parsed.error());
    }
    auto& frame = *parsed;
    switch (frame.body_case()) {
    case wire::FileTransferFrame::kHello:
        if (!validTransferId(frame.hello().transfer_id())) {
            return tl::unexpected(MessageError::kInvalidField);
        }
        return parsed;
    case wire::FileTransferFrame::kMeta:
        if (frame.meta().filename().size() > 512 || frame.meta().filename().find('\0') != std::string::npos) {
            return tl::unexpected(MessageError::kInvalidField);
        }
        return parsed;
    case wire::FileTransferFrame::kChunk:
        if (frame.chunk().data().empty()) {
            return tl::unexpected(MessageError::kInvalidField);
        }
        if (frame.chunk().data().size() > kFileTransferChunkBytes) {
            return tl::unexpected(MessageError::kTooLarge);
        }
        return parsed;
    case wire::FileTransferFrame::kFinish:
        if (!wire::FileErrorCode_IsValid(frame.finish().error()) ||
            (frame.finish().success() && frame.finish().error() != wire::FILE_ERROR_NONE)) {
            return tl::unexpected(MessageError::kInvalidField);
        }
        return parsed;
    default:
        return tl::unexpected(MessageError::kMissingBody);
    }
}
} // namespace ultraterimal::protocol
