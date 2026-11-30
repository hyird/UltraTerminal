#include "platform/zip.protocol.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>
#include <zlib.h>

namespace ultraterimal::agent {
namespace {
constexpr std::size_t kDeflateScratchBytes = 32768;
constexpr std::size_t kCompactOffsetThreshold = 128 * 1024;
constexpr std::size_t kCentralStreamTargetBytes = 64 * 1024;

struct ZipCentralEntry {
    std::string name;
    std::uint16_t method = 0;
    std::uint16_t flags = 0;
    std::uint16_t dosTime = 0;
    std::uint16_t dosDate = 0;
    std::uint32_t crc = 0;
    std::uint64_t compressedSize = 0;
    std::uint64_t uncompressedSize = 0;
    std::uint64_t localHeaderOffset = 0;
    bool directory = false;
};

void appendLe16(std::string& out, std::uint16_t v) {
    out.push_back(static_cast<char>(v & 0xFFu));
    out.push_back(static_cast<char>((v >> 8) & 0xFFu));
}

void appendLe32(std::string& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<char>((v >> (i * 8)) & 0xFFu));
    }
}

void appendLe64(std::string& out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<char>((v >> (i * 8)) & 0xFFu));
    }
}
} // namespace

bool validUtf8(std::string_view text) noexcept {
    std::size_t i = 0;
    while (i < text.size()) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (c < 0x80u) {
            ++i;
            continue;
        }
        std::size_t cont = 0;
        std::uint32_t cp = 0;
        std::uint32_t minCp = 0;
        if ((c & 0xE0u) == 0xC0u) {
            cont = 1;
            cp = c & 0x1Fu;
            minCp = 0x80u;
        } else if ((c & 0xF0u) == 0xE0u) {
            cont = 2;
            cp = c & 0x0Fu;
            minCp = 0x800u;
        } else if ((c & 0xF8u) == 0xF0u) {
            cont = 3;
            cp = c & 0x07u;
            minCp = 0x10000u;
        } else {
            return false;
        }
        if (i + cont >= text.size()) {
            return false;
        }
        for (std::size_t j = 1; j <= cont; ++j) {
            const auto b = static_cast<unsigned char>(text[i + j]);
            if ((b & 0xC0u) != 0x80u) {
                return false;
            }
            cp = (cp << 6) | (b & 0x3Fu);
        }
        if (cp < minCp || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
            return false;
        }
        i += cont + 1;
    }
    return true;
}

struct StreamingZipWriter::Impl {
    std::vector<ZipCentralEntry> central;
    std::string pending;
    std::size_t pendingOffset = 0;
    std::uint64_t streamOffset = 0;
    std::uint64_t totalUncompressed = 0;

    bool entryActive = false;
    bool archiveFinishing = false;
    bool centralFinished = false;
    std::size_t centralIndex = 0;
    std::uint64_t centralOffset = 0;
    std::uint64_t centralBytes = 0;

    ZipCentralEntry activeEntry;
    bool activeDeflate = false;
    bool deflateInitialized = false;
    z_stream zstream{};
    std::array<unsigned char, kDeflateScratchBytes> deflateBuffer{};

    ~Impl() { resetDeflate(); }

    void resetDeflate() noexcept {
        if (deflateInitialized) {
            ::deflateEnd(&zstream);
            deflateInitialized = false;
        }
    }

    void resetOutIfConsumed() noexcept {
        if (pendingOffset > 0 && pendingOffset == pending.size()) {
            pending.clear();
            pendingOffset = 0;
        }
    }

    void appendOut(std::string_view bytes) {
        resetOutIfConsumed();
        pending.append(bytes.data(), bytes.size());
        streamOffset += bytes.size();
    }

    void appendLocalHeader(const ZipCentralEntry& entry, bool zip64Descriptor) {
        // Bit 3 (data descriptor) with 24-byte 64-bit descriptor requires a 0x0001
        // ZIP64 extended information extra field in the local file header per APPNOTE 4.5.3.
        resetOutIfConsumed();
        const std::uint16_t extraSize = zip64Descriptor ? 20u : 0u;
        const std::size_t added = 30u + entry.name.size() + extraSize;
        pending.reserve(pending.size() + added);
        appendLe32(pending, 0x04034b50u);
        appendLe16(pending, 45u);
        appendLe16(pending, entry.flags);
        appendLe16(pending, entry.method);
        appendLe16(pending, entry.dosTime);
        appendLe16(pending, entry.dosDate);
        appendLe32(pending, 0);
        appendLe32(pending, 0);
        appendLe32(pending, 0);
        appendLe16(pending, static_cast<std::uint16_t>(entry.name.size()));
        appendLe16(pending, extraSize);
        pending.append(entry.name);
        if (zip64Descriptor) {
            appendLe16(pending, 0x0001u);
            appendLe16(pending, 16u);
            appendLe64(pending, 0u);
            appendLe64(pending, 0u);
        }
        streamOffset += added;
    }

    void appendDataDescriptor(const ZipCentralEntry& entry) {
        resetOutIfConsumed();
        pending.reserve(pending.size() + 24u);
        appendLe32(pending, 0x08074b50u);
        appendLe32(pending, entry.crc);
        appendLe64(pending, entry.compressedSize);
        appendLe64(pending, entry.uncompressedSize);
        streamOffset += 24u;
    }

    void advanceCentralDirectory(std::size_t targetPendingBytes) {
        if (!archiveFinishing || centralFinished) {
            return;
        }
        resetOutIfConsumed();
        while ((pending.size() - pendingOffset) < targetPendingBytes && centralIndex < central.size()) {
            const auto& entry = central[centralIndex++];
            const bool needZip64 = entry.compressedSize >= 0xFFFFFFFFULL ||
                                   entry.uncompressedSize >= 0xFFFFFFFFULL ||
                                   entry.localHeaderOffset >= 0xFFFFFFFFULL;
            const std::uint16_t extraSize = needZip64 ? 28u : 0u;
            const std::size_t recordBytes = 46u + entry.name.size() + extraSize;
            pending.reserve(pending.size() + recordBytes);
            appendLe32(pending, 0x02014b50u);
            appendLe16(pending, (3u << 8) | 45u);
            appendLe16(pending, 45u);
            appendLe16(pending, entry.flags);
            appendLe16(pending, entry.method);
            appendLe16(pending, entry.dosTime);
            appendLe16(pending, entry.dosDate);
            appendLe32(pending, entry.crc);
            appendLe32(pending, needZip64 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(entry.compressedSize));
            appendLe32(pending, needZip64 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(entry.uncompressedSize));
            appendLe16(pending, static_cast<std::uint16_t>(entry.name.size()));
            appendLe16(pending, extraSize);
            appendLe16(pending, 0);
            appendLe16(pending, 0);
            appendLe16(pending, 0);
            const std::uint32_t unixMode = entry.directory ? 0040755u : 0100644u;
            const std::uint32_t dosAttr = entry.directory ? 0x10u : 0x20u;
            appendLe32(pending, (unixMode << 16) | dosAttr);
            appendLe32(pending, needZip64 ? 0xFFFFFFFFu : static_cast<std::uint32_t>(entry.localHeaderOffset));
            pending.append(entry.name);
            if (needZip64) {
                appendLe16(pending, 0x0001u);
                appendLe16(pending, 24u);
                appendLe64(pending, entry.uncompressedSize);
                appendLe64(pending, entry.compressedSize);
                appendLe64(pending, entry.localHeaderOffset);
            }
            centralBytes += recordBytes;
            streamOffset += recordBytes;
        }

        if (centralIndex >= central.size() && !centralFinished) {
            const std::uint64_t entryCount = central.size();
            const std::uint64_t zip64EocdOffset = streamOffset;

            pending.reserve(pending.size() + 56u + 20u + 22u);
            appendLe32(pending, 0x06064b50u);
            appendLe64(pending, 44);
            appendLe16(pending, (3u << 8) | 45u);
            appendLe16(pending, 45u);
            appendLe32(pending, 0);
            appendLe32(pending, 0);
            appendLe64(pending, entryCount);
            appendLe64(pending, entryCount);
            appendLe64(pending, centralBytes);
            appendLe64(pending, centralOffset);

            appendLe32(pending, 0x07064b50u);
            appendLe32(pending, 0);
            appendLe64(pending, zip64EocdOffset);
            appendLe32(pending, 1);

            appendLe32(pending, 0x06054b50u);
            appendLe16(pending, 0);
            appendLe16(pending, 0);
            appendLe16(pending, entryCount >= 0xFFFFu ? 0xFFFFu : static_cast<std::uint16_t>(entryCount));
            appendLe16(pending, entryCount >= 0xFFFFu ? 0xFFFFu : static_cast<std::uint16_t>(entryCount));
            appendLe32(pending, centralBytes >= 0xFFFFFFFFu ? 0xFFFFFFFFu : static_cast<std::uint32_t>(centralBytes));
            appendLe32(pending, centralOffset >= 0xFFFFFFFFu ? 0xFFFFFFFFu : static_cast<std::uint32_t>(centralOffset));
            appendLe16(pending, 0);
            streamOffset += 56u + 20u + 22u;
            centralFinished = true;
            std::vector<ZipCentralEntry>().swap(central);
        }
    }
};

StreamingZipWriter::StreamingZipWriter() : impl_(std::make_unique<Impl>()) {}
StreamingZipWriter::~StreamingZipWriter() = default;

bool StreamingZipWriter::validArchiveName(std::string_view name) noexcept {
    if (name.empty() || name.size() > 65500u || name.front() == '/' ||
        name.find('\0') != std::string_view::npos || name.find('\\') != std::string_view::npos ||
        !validUtf8(name)) {
        return false;
    }
    const bool trailingSlash = name.back() == '/';
    const std::string_view body = trailingSlash ? name.substr(0, name.size() - 1) : name;
    if (body.empty() || body.back() == '/') {
        return false;
    }
    std::size_t pos = 0;
    while (pos < body.size()) {
        const auto next = body.find('/', pos);
        const auto segment = next == std::string_view::npos ? body.substr(pos) : body.substr(pos, next - pos);
        if (segment.empty() || segment == "." || segment == "..") {
            return false;
        }
        if (segment.size() >= 2 && segment[1] == ':' &&
            ((segment[0] >= 'A' && segment[0] <= 'Z') || (segment[0] >= 'a' && segment[0] <= 'z'))) {
            return false;
        }
        if (next == std::string_view::npos) {
            break;
        }
        pos = next + 1;
    }
    return true;
}

bool StreamingZipWriter::shouldStoreUncompressed(std::string_view name) noexcept {
    const auto slash = name.rfind('/');
    const auto base = slash == std::string_view::npos ? name : name.substr(slash + 1);
    const auto dot = base.rfind('.');
    if (dot == std::string_view::npos || dot + 1 >= base.size()) {
        return false;
    }
    const auto extView = base.substr(dot + 1);
    if (extView.size() > 4) {
        return false;
    }
    std::array<char, 4> lower{};
    for (std::size_t i = 0; i < extView.size(); ++i) {
        const auto c = static_cast<unsigned char>(extView[i]);
        lower[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
    }
    const std::string_view ext(lower.data(), extView.size());
    static constexpr std::array<std::string_view, 24> kPrecompressed{
        "zip", "gz", "bz2", "xz", "7z", "rar", "zst", "lz4",
        "jpg", "jpeg", "png", "webp", "gif", "avif",
        "mp4", "mkv", "mov", "avi", "webm", "mp3", "aac", "flac", "ogg", "opus"};
    return std::find(kPrecompressed.begin(), kPrecompressed.end(), ext) != kPrecompressed.end();
}

std::size_t StreamingZipWriter::pendingBytes() const noexcept {
    return impl_->pending.size() - impl_->pendingOffset;
}

std::string StreamingZipWriter::takeChunk(std::size_t maxBytes) {
    if (maxBytes == 0) {
        return {};
    }
    if (impl_->archiveFinishing && !impl_->centralFinished && pendingBytes() < maxBytes) {
        impl_->advanceCentralDirectory(std::max(maxBytes, kCentralStreamTargetBytes));
    }
    const std::size_t available = pendingBytes();
    if (available == 0) {
        return {};
    }
    const std::size_t take = std::min(available, maxBytes);
    if (impl_->pendingOffset == 0 && take == impl_->pending.size()) {
        std::string chunk = std::move(impl_->pending);
        impl_->pending.clear();
        return chunk;
    }
    std::string chunk = impl_->pending.substr(impl_->pendingOffset, take);
    impl_->pendingOffset += take;
    if (impl_->pendingOffset == impl_->pending.size()) {
        impl_->pending.clear();
        impl_->pendingOffset = 0;
    } else if (impl_->pendingOffset >= kCompactOffsetThreshold && impl_->pendingOffset >= impl_->pending.size() / 2) {
        impl_->pending.erase(0, impl_->pendingOffset);
        impl_->pendingOffset = 0;
    }
    return chunk;
}

wire::FileErrorCode StreamingZipWriter::writeDirectoryEntry(std::string archiveName, std::uint16_t dosTime, std::uint16_t dosDate) {
    if (impl_->entryActive || impl_->archiveFinishing) {
        return wire::FILE_ERROR_IO_FAILED;
    }
    if (archiveName.empty()) {
        return wire::FILE_ERROR_NONE;
    }
    if (archiveName.back() != '/') {
        archiveName.push_back('/');
    }
    if (!validArchiveName(archiveName)) {
        return wire::FILE_ERROR_INVALID_PATH;
    }
    if (impl_->central.size() >= protocol::kMaximumArchiveFiles) {
        return wire::FILE_ERROR_LIMIT_EXCEEDED;
    }
    ZipCentralEntry dirEntry;
    dirEntry.name = std::move(archiveName);
    dirEntry.method = 0;
    dirEntry.flags = 0x0800u; // UTF-8
    dirEntry.dosTime = dosTime;
    dirEntry.dosDate = dosDate;
    dirEntry.localHeaderOffset = impl_->streamOffset;
    dirEntry.directory = true;
    impl_->appendLocalHeader(dirEntry, false);
    impl_->central.push_back(std::move(dirEntry));
    return wire::FILE_ERROR_NONE;
}

wire::FileErrorCode StreamingZipWriter::beginFileEntry(std::string archiveName, std::uint16_t dosTime, std::uint16_t dosDate) {
    if (impl_->entryActive || impl_->archiveFinishing) {
        return wire::FILE_ERROR_IO_FAILED;
    }
    if (archiveName.empty() || archiveName.back() == '/' || !validArchiveName(archiveName)) {
        return wire::FILE_ERROR_INVALID_PATH;
    }
    if (impl_->central.size() >= protocol::kMaximumArchiveFiles) {
        return wire::FILE_ERROR_LIMIT_EXCEEDED;
    }
    impl_->resetDeflate();
    impl_->activeEntry = ZipCentralEntry{};
    impl_->activeEntry.name = std::move(archiveName);
    impl_->activeDeflate = !shouldStoreUncompressed(impl_->activeEntry.name);
    impl_->activeEntry.method = impl_->activeDeflate ? Z_DEFLATED : 0u;
    impl_->activeEntry.flags = 0x0808u; // UTF-8 + Data Descriptor
    impl_->activeEntry.dosTime = dosTime;
    impl_->activeEntry.dosDate = dosDate;
    impl_->activeEntry.crc = static_cast<std::uint32_t>(::crc32(0L, Z_NULL, 0));
    impl_->activeEntry.localHeaderOffset = impl_->streamOffset;
    impl_->activeEntry.directory = false;

    if (impl_->activeDeflate) {
        std::memset(&impl_->zstream, 0, sizeof(impl_->zstream));
        if (::deflateInit2(&impl_->zstream, Z_BEST_SPEED, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
            return wire::FILE_ERROR_IO_FAILED;
        }
        impl_->deflateInitialized = true;
    }
    impl_->entryActive = true;
    impl_->appendLocalHeader(impl_->activeEntry, true);
    return wire::FILE_ERROR_NONE;
}

wire::FileErrorCode StreamingZipWriter::feedFileBytes(std::span<const unsigned char> data) {
    if (!impl_->entryActive || impl_->archiveFinishing) {
        return wire::FILE_ERROR_IO_FAILED;
    }
    if (data.empty()) {
        return wire::FILE_ERROR_NONE;
    }
    if (data.size() > protocol::kMaximumArchiveBytes - impl_->totalUncompressed) {
        impl_->resetDeflate();
        impl_->entryActive = false;
        return wire::FILE_ERROR_LIMIT_EXCEEDED;
    }

    std::size_t offset = 0;
    const std::size_t maxChunk = static_cast<std::size_t>(std::numeric_limits<uInt>::max());
    while (offset < data.size()) {
        const auto part = static_cast<uInt>(std::min(data.size() - offset, maxChunk));
        const unsigned char* ptr = data.data() + offset;
        impl_->totalUncompressed += part;
        impl_->activeEntry.uncompressedSize += part;
        impl_->activeEntry.crc = static_cast<std::uint32_t>(::crc32(impl_->activeEntry.crc, ptr, part));
        if (!impl_->activeDeflate) {
            impl_->activeEntry.compressedSize += part;
            impl_->appendOut(std::string_view(reinterpret_cast<const char*>(ptr), part));
        } else {
            impl_->zstream.next_in = const_cast<Bytef*>(ptr);
            impl_->zstream.avail_in = part;
            while (impl_->zstream.avail_in > 0) {
                impl_->zstream.next_out = impl_->deflateBuffer.data();
                impl_->zstream.avail_out = static_cast<uInt>(impl_->deflateBuffer.size());
                const int rc = ::deflate(&impl_->zstream, Z_NO_FLUSH);
                if (rc != Z_OK) {
                    impl_->resetDeflate();
                    impl_->entryActive = false;
                    return wire::FILE_ERROR_IO_FAILED;
                }
                const std::size_t produced = impl_->deflateBuffer.size() - impl_->zstream.avail_out;
                if (produced > 0) {
                    impl_->activeEntry.compressedSize += produced;
                    impl_->appendOut(std::string_view(reinterpret_cast<const char*>(impl_->deflateBuffer.data()), produced));
                }
            }
        }
        offset += part;
    }
    return wire::FILE_ERROR_NONE;
}

wire::FileErrorCode StreamingZipWriter::finishFileEntry() {
    if (!impl_->entryActive || impl_->archiveFinishing) {
        return wire::FILE_ERROR_IO_FAILED;
    }
    if (impl_->activeDeflate) {
        impl_->zstream.next_in = nullptr;
        impl_->zstream.avail_in = 0;
        while (true) {
            impl_->zstream.next_out = impl_->deflateBuffer.data();
            impl_->zstream.avail_out = static_cast<uInt>(impl_->deflateBuffer.size());
            const int rc = ::deflate(&impl_->zstream, Z_FINISH);
            const std::size_t produced = impl_->deflateBuffer.size() - impl_->zstream.avail_out;
            if (produced > 0) {
                impl_->activeEntry.compressedSize += produced;
                impl_->appendOut(std::string_view(reinterpret_cast<const char*>(impl_->deflateBuffer.data()), produced));
            }
            if (rc == Z_STREAM_END) {
                break;
            }
            if ((rc != Z_OK && rc != Z_BUF_ERROR) || (rc == Z_BUF_ERROR && produced == 0)) {
                impl_->resetDeflate();
                impl_->entryActive = false;
                return wire::FILE_ERROR_IO_FAILED;
            }
        }
        impl_->resetDeflate();
    }
    impl_->appendDataDescriptor(impl_->activeEntry);
    impl_->central.push_back(std::move(impl_->activeEntry));
    impl_->entryActive = false;
    return wire::FILE_ERROR_NONE;
}

void StreamingZipWriter::finishArchive() {
    if (impl_->archiveFinishing || impl_->entryActive) {
        return;
    }
    impl_->archiveFinishing = true;
    impl_->centralOffset = impl_->streamOffset;
    impl_->centralBytes = 0;
    impl_->centralIndex = 0;
    impl_->advanceCentralDirectory(kCentralStreamTargetBytes);
}

} // namespace ultraterimal::agent
