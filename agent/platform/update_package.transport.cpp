#include "update_package.transport.h"

#include <algorithm>
#include <array>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <openssl/evp.h>

#include "platform/platform.transport.h"

#ifdef _WIN32
#include "platform/windows/handle.types.h"
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "platform/linux/posix.transport.h"
#endif

namespace ultraterimal::agent {
namespace {
class PackageDigest {
  public:
    bool initialize() { return digest_ && EVP_DigestInit_ex(digest_.get(), EVP_sha256(), nullptr) == 1; }
    bool append(std::string_view bytes) { return EVP_DigestUpdate(digest_.get(), bytes.data(), bytes.size()) == 1; }
    bool matches(std::string_view expected) {
        std::array<unsigned char, 32> hash{};
        unsigned count = 0;
        if (EVP_DigestFinal_ex(digest_.get(), hash.data(), &count) != 1 || count != hash.size()) {
            return false;
        }
        constexpr std::string_view hex = "0123456789abcdef";
        for (std::size_t i = 0; i < hash.size(); ++i) {
            if (expected[2 * i] != hex[hash[i] >> 4] || expected[2 * i + 1] != hex[hash[i] & 15]) {
                return false;
            }
        }
        return true;
    }

  private:
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> digest_{EVP_MD_CTX_new(), EVP_MD_CTX_free};
};
} // namespace

std::filesystem::path updatePackagePath(const std::filesystem::path& directory) {
#ifdef _WIN32
    return directory / L"package.msi";
#else
    return directory / "agent.new";
#endif
}

bool matchesUpdatePackage(const std::filesystem::path& path, const wire::AgentUpdate& update) {
    if (!protocol::validUpdate(update)) {
        return false;
    }
#ifdef _WIN32
    UniqueHandle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    BY_HANDLE_FILE_INFORMATION info{};
    if (!file || GetFileType(file.get()) != FILE_TYPE_DISK || !GetFileInformationByHandle(file.get(), &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) || info.nFileSizeHigh || info.nFileSizeLow != update.size()) {
        return false;
    }
#else
    UniqueFd file(::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
    struct stat info{};
    if (!file || ::fstat(file.get(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_size != static_cast<off_t>(update.size())) {
        return false;
    }
#endif
    PackageDigest digest;
    if (!digest.initialize()) {
        return false;
    }
    std::array<char, protocol::kUpdateChunkBytes> buffer;
    auto remaining = update.size();
    for (;;) {
        const auto limit = static_cast<std::size_t>(std::min<std::uint64_t>(remaining + 1, buffer.size()));
#ifdef _WIN32
        DWORD count = 0;
        if (!ReadFile(file.get(), buffer.data(), static_cast<DWORD>(limit), &count, nullptr)) {
            return false;
        }
#else
        const auto count = ::read(file.get(), buffer.data(), limit);
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
#endif
        if (!count) {
            return !remaining && digest.matches(update.sha256());
        }
        const auto size = static_cast<std::size_t>(count);
        if (size > remaining || !digest.append({buffer.data(), size})) {
            return false;
        }
        remaining -= size;
    }
}

struct UpdatePackageWriter::State {
    std::unique_ptr<FileUploadSink> file;
    PackageDigest digest;
    std::uint64_t size;
    std::string sha256;

    State(const std::filesystem::path& directory, const wire::AgentUpdate& update) : size(update.size()), sha256(update.sha256()) {
        if (!protocol::validUpdate(update) || !digest.initialize()) {
            throw std::runtime_error("Invalid update descriptor or digest");
        }
        const auto path = updatePackagePath(directory).u8string();
        auto opened = FileUploadSink::open({reinterpret_cast<const char*>(path.data()), path.size()}, true);
        if (!opened) {
            throw std::runtime_error("Cannot open update staging file");
        }
        file = std::move(*opened);
    }
};

UpdatePackageWriter::UpdatePackageWriter(const std::filesystem::path& directory, const wire::AgentUpdate& update) : state_(std::make_unique<State>(directory, update)) {}
UpdatePackageWriter::~UpdatePackageWriter() = default;
std::uint64_t UpdatePackageWriter::bytesWritten() const noexcept { return state_->file->bytesWritten(); }
void UpdatePackageWriter::write(const wire::AgentUpdateChunk& chunk) {
    if (!protocol::validUpdateChunk(chunk, bytesWritten(), state_->size) || !state_->digest.append(chunk.data()) || state_->file->writeChunk(chunk.data()) != wire::FILE_ERROR_NONE) {
        throw std::runtime_error("Invalid or unwritable update chunk");
    }
}
void UpdatePackageWriter::commit() {
    if (bytesWritten() != state_->size || !state_->digest.matches(state_->sha256) || state_->file->commit() != wire::FILE_ERROR_NONE) {
        throw std::runtime_error("Cannot verify or publish update package");
    }
}
} // namespace ultraterimal::agent
