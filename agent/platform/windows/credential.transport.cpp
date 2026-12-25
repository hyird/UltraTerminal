#include "credential.transport.h"

#include <array>
#include <cstring>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include <windows.h>

#include <bcrypt.h>
#include <dpapi.h>
#include <sddl.h>

#include "platform/windows/handle.types.h"

namespace ultraterimal::agent {
namespace {
constexpr std::array<unsigned char, 4> kEntropyMagic{'U', 'T', 'C', '2'};
constexpr std::size_t kEntropyBytes = 32;
constexpr wchar_t kServiceAccountName[] = L"NT SERVICE\\UltraterimalAgent";
constexpr wchar_t kEntropyFilename[] = L".service.entropy";

class ProtectedBuffer {
  public:
    DATA_BLOB blob{};
    ~ProtectedBuffer() {
        if (blob.pbData) {
            SecureZeroMemory(blob.pbData, blob.cbData);
            LocalFree(blob.pbData);
        }
    }
};

void require(BOOL success, const char* operation) {
    if (!success) {
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), operation);
    }
}

std::optional<std::wstring> enabledServiceSidString() noexcept {
    HANDLE rawToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &rawToken)) {
        return std::nullopt;
    }
    UniqueHandle token(rawToken);
    alignas(SID) std::array<BYTE, SECURITY_MAX_SID_SIZE> serviceSid{};
    DWORD sidSize = static_cast<DWORD>(serviceSid.size());
    std::array<wchar_t, 128> domain{};
    DWORD domainSize = static_cast<DWORD>(domain.size());
    SID_NAME_USE use{};
    if (!LookupAccountNameW(nullptr, kServiceAccountName, serviceSid.data(), &sidSize, domain.data(), &domainSize, &use) ||
        !IsValidSid(serviceSid.data())) {
        return std::nullopt;
    }
    DWORD groupsSize = 0;
    (void)GetTokenInformation(token.get(), TokenGroups, nullptr, 0, &groupsSize);
    if (!groupsSize || groupsSize > 256 * 1024) {
        return std::nullopt;
    }
    std::vector<BYTE> groupBytes(groupsSize);
    if (!GetTokenInformation(token.get(), TokenGroups, groupBytes.data(), groupsSize, &groupsSize)) {
        return std::nullopt;
    }
    const auto* groups = reinterpret_cast<const TOKEN_GROUPS*>(groupBytes.data());
    for (DWORD i = 0; i < groups->GroupCount; ++i) {
        const DWORD attrs = groups->Groups[i].Attributes;
        if ((attrs & SE_GROUP_ENABLED) != 0 && (attrs & SE_GROUP_USE_FOR_DENY_ONLY) == 0 &&
            EqualSid(groups->Groups[i].Sid, serviceSid.data())) {
            UniqueLocalMem<wchar_t> sidText;
            if (ConvertSidToStringSidW(serviceSid.data(), sidText.put()) && sidText) {
                return std::wstring(sidText.get());
            }
            return std::nullopt;
        }
    }
    return std::nullopt;
}

std::optional<std::wstring> localSystemTargetServiceSidString() noexcept {
    HANDLE rawToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &rawToken)) {
        return std::nullopt;
    }
    UniqueHandle token(rawToken);
    DWORD userSize = 0;
    (void)GetTokenInformation(token.get(), TokenUser, nullptr, 0, &userSize);
    if (!userSize || userSize > 4096) {
        return std::nullopt;
    }
    std::vector<BYTE> userBytes(userSize);
    if (!GetTokenInformation(token.get(), TokenUser, userBytes.data(), userSize, &userSize)) {
        return std::nullopt;
    }
    const auto* user = reinterpret_cast<const TOKEN_USER*>(userBytes.data());
    if (!IsWellKnownSid(user->User.Sid, WinLocalSystemSid)) {
        return std::nullopt;
    }
    alignas(SID) std::array<BYTE, SECURITY_MAX_SID_SIZE> serviceSid{};
    DWORD sidSize = static_cast<DWORD>(serviceSid.size());
    std::array<wchar_t, 128> domain{};
    DWORD domainSize = static_cast<DWORD>(domain.size());
    SID_NAME_USE use{};
    if (!LookupAccountNameW(nullptr, kServiceAccountName, serviceSid.data(), &sidSize, domain.data(), &domainSize, &use) ||
        !IsValidSid(serviceSid.data())) {
        return std::nullopt;
    }
    // Reject restricted desktop worker tokens where the service SID is deny-only.
    DWORD groupsSize = 0;
    (void)GetTokenInformation(token.get(), TokenGroups, nullptr, 0, &groupsSize);
    if (groupsSize > 0 && groupsSize <= 256 * 1024) {
        std::vector<BYTE> groupBytes(groupsSize);
        if (GetTokenInformation(token.get(), TokenGroups, groupBytes.data(), groupsSize, &groupsSize)) {
            const auto* groups = reinterpret_cast<const TOKEN_GROUPS*>(groupBytes.data());
            for (DWORD i = 0; i < groups->GroupCount; ++i) {
                const DWORD attrs = groups->Groups[i].Attributes;
                if ((attrs & SE_GROUP_USE_FOR_DENY_ONLY) != 0 && EqualSid(groups->Groups[i].Sid, serviceSid.data())) {
                    return std::nullopt;
                }
            }
        }
    }
    UniqueLocalMem<wchar_t> sidText;
    if (ConvertSidToStringSidW(serviceSid.data(), sidText.put()) && sidText) {
        return std::wstring(sidText.get());
    }
    return std::nullopt;
}

UniqueLocalMem<void> buildCredentialSecurityDescriptor(const std::optional<std::wstring>& serviceSid, bool serviceOnly) {
    // When running inside the service with an enabled service SID, restrict the entropy
    // secret (and service-managed credential files) strictly to NT SERVICE\UltraterimalAgent
    // so LocalSystem desktop workers with the service SID denied cannot open or decrypt them.
    const std::wstring sddl = (serviceSid && serviceOnly)
                                  ? (L"D:P(A;;FA;;;" + *serviceSid + L")")
                                  : L"D:P(A;;FA;;;SY)(A;;FA;;;OW)";
    UniqueLocalMem<void> sd;
    require(ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, sd.put(), nullptr), "Create credential security descriptor");
    return sd;
}

std::vector<unsigned char> readRegularFileExact(const std::filesystem::path& path, std::size_t maxBytes) {
    // FILE_FLAG_OPEN_REPARSE_POINT prevents symlink/junction redirection TOCTOU.
    UniqueHandle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!file) {
        throw std::runtime_error("Cannot open device credential");
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(file.get(), &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) {
        throw std::runtime_error("Invalid device credential file type");
    }
    ULARGE_INTEGER size{};
    size.LowPart = info.nFileSizeLow;
    size.HighPart = info.nFileSizeHigh;
    if (size.QuadPart == 0 || size.QuadPart > maxBytes) {
        throw std::runtime_error("Invalid protected credential length");
    }
    std::vector<unsigned char> bytes(static_cast<std::size_t>(size.QuadPart));
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        DWORD readBytes = 0;
        if (!ReadFile(file.get(), bytes.data() + offset, static_cast<DWORD>(bytes.size() - offset), &readBytes, nullptr)) {
            require(FALSE, "ReadFile credential");
        }
        if (readBytes == 0) {
            break;
        }
        offset += readBytes;
    }
    bytes.resize(offset);
    if (bytes.empty()) {
        throw std::runtime_error("Invalid protected credential length");
    }
    return bytes;
}

void writeFileNewWithSecurity(const std::filesystem::path& path, std::span<const unsigned char> data,
                              const std::optional<std::wstring>& serviceSid, bool serviceOnly) {
    auto sd = buildCredentialSecurityDescriptor(serviceSid, serviceOnly);
    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), sd.get(), FALSE};
    UniqueHandle file(CreateFileW(path.c_str(), GENERIC_WRITE | DELETE, 0, &sa, CREATE_NEW,
                                  FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!file) {
        require(FALSE, "CreateFile credential");
    }
    try {
        DWORD written = 0;
        require(WriteFile(file.get(), data.data(), static_cast<DWORD>(data.size()), &written, nullptr), "WriteFile credential");
        if (written != data.size()) {
            throw std::runtime_error("Incomplete credential write");
        }
        require(FlushFileBuffers(file.get()), "FlushFileBuffers credential");
    } catch (...) {
        // Delete the file we created by handle, without a close/reopen path race.
        FILE_DISPOSITION_INFO disposition{TRUE};
        SetFileInformationByHandle(file.get(), FileDispositionInfo, &disposition, sizeof(disposition));
        throw;
    }
}

std::vector<unsigned char> protectBlob(std::string_view value, std::span<const std::uint8_t> entropy) {
    if (value.empty() || value.size() > 4096) {
        throw std::runtime_error("Invalid credential length");
    }
    DATA_BLOB input{static_cast<DWORD>(value.size()), reinterpret_cast<BYTE*>(const_cast<char*>(value.data()))};
    DATA_BLOB entropyBlob{};
    DATA_BLOB* entropyPtr = nullptr;
    if (!entropy.empty()) {
        entropyBlob.cbData = static_cast<DWORD>(entropy.size());
        entropyBlob.pbData = const_cast<BYTE*>(entropy.data());
        entropyPtr = &entropyBlob;
    }
    ProtectedBuffer encrypted;
    require(CryptProtectData(&input, L"Ultraterimal device credential", entropyPtr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &encrypted.blob), "CryptProtectData");

    std::vector<unsigned char> output;
    if (!entropy.empty()) {
        output.reserve(kEntropyMagic.size() + encrypted.blob.cbData);
        output.insert(output.end(), kEntropyMagic.begin(), kEntropyMagic.end());
    } else {
        output.reserve(encrypted.blob.cbData);
    }
    output.insert(output.end(), encrypted.blob.pbData, encrypted.blob.pbData + encrypted.blob.cbData);
    return output;
}

std::string unprotectBlob(std::span<const unsigned char> cipherBytes, std::span<const std::uint8_t> entropy) {
    DATA_BLOB input{static_cast<DWORD>(cipherBytes.size()), const_cast<BYTE*>(cipherBytes.data())};
    DATA_BLOB entropyBlob{};
    DATA_BLOB* entropyPtr = nullptr;
    if (!entropy.empty()) {
        entropyBlob.cbData = static_cast<DWORD>(entropy.size());
        entropyBlob.pbData = const_cast<BYTE*>(entropy.data());
        entropyPtr = &entropyBlob;
    }
    ProtectedBuffer plain;
    require(CryptUnprotectData(&input, nullptr, entropyPtr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &plain.blob), "CryptUnprotectData");
    if (plain.blob.cbData == 0 || plain.blob.cbData > 4096) {
        throw std::runtime_error("Invalid device credential length");
    }
    return {reinterpret_cast<const char*>(plain.blob.pbData), plain.blob.cbData};
}

bool hasEntropyHeader(std::span<const unsigned char> bytes) noexcept {
    return bytes.size() > kEntropyMagic.size() &&
           std::memcmp(bytes.data(), kEntropyMagic.data(), kEntropyMagic.size()) == 0;
}

std::array<std::uint8_t, kEntropyBytes> loadOrCreateServiceEntropy(const std::filesystem::path& directory, const std::wstring& serviceSid) {
    static std::mutex entropyMutex;
    const std::lock_guard lock(entropyMutex);

    const auto entropyPath = directory / kEntropyFilename;
    const DWORD attrs = GetFileAttributesW(entropyPath.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES) {
        const auto existing = readRegularFileExact(entropyPath, kEntropyBytes);
        if (existing.size() != kEntropyBytes) {
            throw std::runtime_error("Invalid service credential entropy length");
        }
        std::array<std::uint8_t, kEntropyBytes> out{};
        std::memcpy(out.data(), existing.data(), kEntropyBytes);
        return out;
    }
    if (GetLastError() != ERROR_FILE_NOT_FOUND) {
        require(FALSE, "Inspect service credential entropy");
    }

    std::array<std::uint8_t, kEntropyBytes> generated{};
    if (BCryptGenRandom(nullptr, generated.data(), static_cast<ULONG>(generated.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) {
        throw std::runtime_error("Cannot generate service credential entropy");
    }
    try {
        writeFileNewWithSecurity(entropyPath, generated, serviceSid, /*serviceOnly=*/true);
    } catch (const std::system_error& error) {
        if (error.code().value() != ERROR_FILE_EXISTS) {
            throw;
        }
        const auto existing = readRegularFileExact(entropyPath, kEntropyBytes);
        if (existing.size() != kEntropyBytes) {
            throw std::runtime_error("Invalid service credential entropy length");
        }
        std::memcpy(generated.data(), existing.data(), kEntropyBytes);
    }
    return generated;
}
} // namespace

void saveCredentialWithEntropy(const std::filesystem::path& path, std::string_view value, std::span<const std::uint8_t> entropy) {
    if (entropy.empty()) {
        throw std::invalid_argument("Credential entropy cannot be empty");
    }
    const auto serviceSid = enabledServiceSidString();
    const auto encoded = protectBlob(value, entropy);
    writeFileNewWithSecurity(path, encoded, serviceSid, /*serviceOnly=*/serviceSid.has_value());
}

std::string loadCredentialWithEntropy(const std::filesystem::path& path, std::span<const std::uint8_t> entropy) {
    if (entropy.empty()) {
        throw std::invalid_argument("Credential entropy cannot be empty");
    }
    const auto bytes = readRegularFileExact(path, 16384 + kEntropyMagic.size());
    if (!hasEntropyHeader(bytes)) {
        throw std::runtime_error("Credential missing service entropy header");
    }
    return unprotectBlob(std::span<const unsigned char>(bytes).subspan(kEntropyMagic.size()), entropy);
}

void saveEnrolledCredential(const std::filesystem::path& path, std::string_view value) {
    auto serviceSid = enabledServiceSidString();
    if (!serviceSid) {
        serviceSid = localSystemTargetServiceSidString();
    }
    if (serviceSid) {
        const auto entropy = loadOrCreateServiceEntropy(path.parent_path(), *serviceSid);
        const auto encoded = protectBlob(value, entropy);
        writeFileNewWithSecurity(path, encoded, serviceSid, /*serviceOnly=*/true);
        return;
    }
    saveCredential(path, value);
}

void saveCredential(const std::filesystem::path& path, std::string_view value) {
    const auto serviceSid = enabledServiceSidString();
    if (serviceSid) {
        const auto entropy = loadOrCreateServiceEntropy(path.parent_path(), *serviceSid);
        const auto encoded = protectBlob(value, entropy);
        writeFileNewWithSecurity(path, encoded, serviceSid, /*serviceOnly=*/true);
        return;
    }
    const auto encoded = protectBlob(value, {});
    writeFileNewWithSecurity(path, encoded, std::nullopt, /*serviceOnly=*/false);
}

std::string loadCredential(const std::filesystem::path& path) {
    const auto serviceSid = enabledServiceSidString();
    if (serviceSid) {
        const auto entropy = loadOrCreateServiceEntropy(path.parent_path(), *serviceSid);
        return loadCredentialWithEntropy(path, entropy);
    }
    const auto bytes = readRegularFileExact(path, 16384 + kEntropyMagic.size());
    if (hasEntropyHeader(bytes)) {
        throw std::runtime_error("Service-isolated credential cannot be decrypted outside the service identity");
    }
    return unprotectBlob(bytes, {});
}
} // namespace ultraterimal::agent
