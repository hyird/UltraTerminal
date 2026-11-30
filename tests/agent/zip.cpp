#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <zlib.h>

#include "platform/zip.protocol.h"

namespace {
void check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::abort();
    }
}

std::uint16_t readLe16(const std::string& data, std::size_t off) {
    return static_cast<std::uint16_t>(static_cast<unsigned char>(data[off])) |
           (static_cast<std::uint16_t>(static_cast<unsigned char>(data[off + 1])) << 8);
}

std::uint32_t readLe32(const std::string& data, std::size_t off) {
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        value |= static_cast<std::uint32_t>(static_cast<unsigned char>(data[off + i])) << (i * 8);
    }
    return value;
}

std::uint64_t readLe64(const std::string& data, std::size_t off) {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(static_cast<unsigned char>(data[off + i])) << (i * 8);
    }
    return value;
}

std::string inflateRaw(std::string_view compressed, std::size_t expectedSize) {
    z_stream zs{};
    check(::inflateInit2(&zs, -MAX_WBITS) == Z_OK, "inflateInit2");
    std::string out(expectedSize, '\0');
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(compressed.data()));
    zs.avail_in = static_cast<uInt>(compressed.size());
    zs.next_out = reinterpret_cast<Bytef*>(out.data());
    zs.avail_out = static_cast<uInt>(out.size());
    const int rc = ::inflate(&zs, Z_FINISH);
    check(rc == Z_STREAM_END, "inflate Z_STREAM_END");
    check(zs.total_out == expectedSize, "inflate size");
    ::inflateEnd(&zs);
    return out;
}

struct ParsedEntry {
    std::uint16_t method = 0;
    std::uint32_t crc = 0;
    std::uint64_t compSize = 0;
    std::uint64_t uncompSize = 0;
    std::string data;
    bool directory = false;
};
} // namespace

int main() {
    using namespace ultraterimal::agent;
    using namespace ultraterimal::wire;

    static_assert(noexcept(StreamingZipWriter::shouldStoreUncompressed("a.zip")));
    check(StreamingZipWriter::shouldStoreUncompressed("dir.v1/photo.JPG"), "case-insensitive store");
    check(StreamingZipWriter::shouldStoreUncompressed("archive.tar.gz"), "gz store");
    check(!StreamingZipWriter::shouldStoreUncompressed("dir.zip/README"), "dir dot ignored");
    check(!StreamingZipWriter::shouldStoreUncompressed("notes.txt"), "txt deflated");

    check(!StreamingZipWriter::validArchiveName(""), "empty name rejected");
    check(!StreamingZipWriter::validArchiveName("/abs/file.txt"), "leading slash rejected");
    check(!StreamingZipWriter::validArchiveName("bad\\slash.txt"), "backslash rejected");
    check(!StreamingZipWriter::validArchiveName("dir/../escape.txt"), "dotdot rejected");
    check(!StreamingZipWriter::validArchiveName("a//"), "trailing double slash rejected");
    check(!StreamingZipWriter::validArchiveName("a//b.txt"), "embedded double slash rejected");
    check(!StreamingZipWriter::validArchiveName("C:/windows/win.ini"), "drive letter segment rejected");
    check(!StreamingZipWriter::validArchiveName("bad\xFFutf8.txt"), "invalid utf8 rejected");
    check(StreamingZipWriter::validArchiveName("root/中文/hello.txt"), "utf8 accepted");

    StreamingZipWriter writer;
    check(writer.beginFileEntry("../bad", 0, 0) == FILE_ERROR_INVALID_PATH, "reject traversal");
    check(writer.writeDirectoryEntry("pkg/empty", 0x1234, 0x5678) == FILE_ERROR_NONE, "dir entry");

    const std::string textPayload = "hello ultraterimal zip64 streaming deflate test! hello ultraterimal!";
    check(writer.beginFileEntry("pkg/中文.txt", 0x1234, 0x5678) == FILE_ERROR_NONE, "begin text");
    check(writer.beginFileEntry("pkg/dup.txt", 0, 0) == FILE_ERROR_IO_FAILED, "reject nested begin");
    check(writer.feedFileBytes(std::span<const unsigned char>(reinterpret_cast<const unsigned char*>(textPayload.data()), 20)) == FILE_ERROR_NONE, "feed 1");
    check(writer.feedFileBytes(std::span<const unsigned char>(reinterpret_cast<const unsigned char*>(textPayload.data() + 20), textPayload.size() - 20)) == FILE_ERROR_NONE, "feed 2");
    check(writer.finishFileEntry() == FILE_ERROR_NONE, "finish text");

    const std::string pngPayload = "\x89PNG\r\n\x1a\nFAKE_PNG_BYTES_0123456789";
    check(writer.beginFileEntry("pkg/image.png", 0x1234, 0x5678) == FILE_ERROR_NONE, "begin png");
    check(writer.feedFileBytes(std::span<const unsigned char>(reinterpret_cast<const unsigned char*>(pngPayload.data()), pngPayload.size())) == FILE_ERROR_NONE, "feed png");
    check(writer.finishFileEntry() == FILE_ERROR_NONE, "finish png");
    writer.finishArchive();

    std::string archive;
    while (true) {
        auto chunk = writer.takeChunk(29);
        if (chunk.empty()) {
            break;
        }
        archive.append(chunk);
    }

    std::map<std::string, ParsedEntry> localEntries;
    std::size_t pos = 0;
    while (pos + 4 <= archive.size() && readLe32(archive, pos) == 0x04034b50u) {
        check(pos + 30 <= archive.size(), "lfh bounds");
        const std::uint16_t flags = readLe16(archive, pos + 6);
        const std::uint16_t method = readLe16(archive, pos + 8);
        const std::uint16_t nameLen = readLe16(archive, pos + 26);
        const std::uint16_t extraLen = readLe16(archive, pos + 28);
        pos += 30;
        check(pos + nameLen + extraLen <= archive.size(), "lfh name bounds");
        const std::string name = archive.substr(pos, nameLen);
        const std::string extra = archive.substr(pos + nameLen, extraLen);
        pos += nameLen + extraLen;

        ParsedEntry entry;
        entry.method = method;
        entry.directory = !name.empty() && name.back() == '/';
        if (!entry.directory) {
            check((flags & 0x0808u) == 0x0808u, "utf8 + dd flags");
            check(extra.size() >= 20, "zip64 lfh extra present");
            check(readLe16(extra, 0) == 0x0001u && readLe16(extra, 2) == 16u, "zip64 extra header");
            const std::size_t ddPos = archive.find("PK\x07\x08", pos);
            check(ddPos != std::string::npos && ddPos + 24 <= archive.size(), "24-byte data descriptor");
            entry.crc = readLe32(archive, ddPos + 4);
            entry.compSize = readLe64(archive, ddPos + 8);
            entry.uncompSize = readLe64(archive, ddPos + 16);
            check(ddPos - pos == entry.compSize, "compressed payload size");
            const std::string_view rawPayload(archive.data() + pos, entry.compSize);
            if (method == 0) {
                entry.data.assign(rawPayload);
            } else {
                check(method == Z_DEFLATED, "deflate method");
                entry.data = inflateRaw(rawPayload, static_cast<std::size_t>(entry.uncompSize));
            }
            const auto actualCrc = static_cast<std::uint32_t>(::crc32(0L, reinterpret_cast<const Bytef*>(entry.data.data()), static_cast<uInt>(entry.data.size())));
            check(actualCrc == entry.crc, "crc32 match");
            pos = ddPos + 24;
        }
        localEntries.emplace(name, std::move(entry));
    }

    check(localEntries.size() == 3, "entry count");
    check(localEntries.at("pkg/empty/").directory, "dir entry");
    check(localEntries.at("pkg/中文.txt").data == textPayload, "deflate text payload");
    check(localEntries.at("pkg/image.png").method == 0, "png stored");
    check(localEntries.at("pkg/image.png").data == pngPayload, "png payload");

    const std::size_t cdStart = pos;
    std::size_t cdEntries = 0;
    while (pos + 4 <= archive.size() && readLe32(archive, pos) == 0x02014b50u) {
        check(pos + 46 <= archive.size(), "cd bounds");
        const std::uint16_t madeBy = readLe16(archive, pos + 4);
        check((madeBy >> 8) == 3u, "unix madeBy");
        const std::uint16_t nameLen = readLe16(archive, pos + 28);
        const std::uint16_t extraLen = readLe16(archive, pos + 30);
        const std::uint16_t commentLen = readLe16(archive, pos + 32);
        const std::uint32_t extAttr = readLe32(archive, pos + 38);
        const std::string name = archive.substr(pos + 46, nameLen);
        if (!name.empty() && name.back() == '/') {
            check((extAttr >> 16) == 0040755u, "unix dir mode");
        } else {
            check((extAttr >> 16) == 0100644u, "unix file mode");
        }
        pos += 46 + nameLen + extraLen + commentLen;
        ++cdEntries;
    }
    check(cdEntries == 3, "cd count");
    const std::size_t cdSize = pos - cdStart;

    check(pos + 56 + 20 + 22 == archive.size(), "eocd tail size");
    check(readLe32(archive, pos) == 0x06064b50u, "zip64 eocd magic");
    check(readLe64(archive, pos + 40) == cdSize, "zip64 cd size");
    check(readLe64(archive, pos + 48) == cdStart, "zip64 cd offset");
    check(readLe32(archive, pos + 56) == 0x07064b50u, "zip64 locator magic");
    check(readLe64(archive, pos + 64) == pos, "zip64 locator offset");
    check(readLe32(archive, pos + 76) == 0x06054b50u, "eocd magic");
    check(readLe16(archive, pos + 86) == 3u, "eocd entries");
    return 0;
}
