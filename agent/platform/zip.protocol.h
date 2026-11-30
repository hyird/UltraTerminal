#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "ultraterimal/protocol/file.protocol.h"

namespace ultraterimal::agent {
bool validUtf8(std::string_view text) noexcept;

// OS-independent streaming ZIP64 writer shared by Windows and Linux file transports.
class StreamingZipWriter {
  public:
    StreamingZipWriter();
    ~StreamingZipWriter();
    StreamingZipWriter(const StreamingZipWriter&) = delete;
    StreamingZipWriter& operator=(const StreamingZipWriter&) = delete;

    static bool shouldStoreUncompressed(std::string_view name) noexcept;
    static bool validArchiveName(std::string_view name) noexcept;

    std::size_t pendingBytes() const noexcept;
    std::string takeChunk(std::size_t maxBytes);

    wire::FileErrorCode writeDirectoryEntry(std::string archiveName, std::uint16_t dosTime, std::uint16_t dosDate);
    wire::FileErrorCode beginFileEntry(std::string archiveName, std::uint16_t dosTime, std::uint16_t dosDate);
    wire::FileErrorCode feedFileBytes(std::span<const unsigned char> data);
    wire::FileErrorCode finishFileEntry();
    void finishArchive();

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ultraterimal::agent
