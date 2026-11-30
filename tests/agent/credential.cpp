#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

#include <windows.h>

#include "platform/windows/credential.transport.h"

int main() {
    using namespace ultraterimal::agent;
    auto path = std::filesystem::temp_directory_path() / (L"ultraterimal-credential-" + std::to_wstring(GetCurrentProcessId()) + L".bin");
    auto isolatedPath = std::filesystem::temp_directory_path() / (L"ultraterimal-credential-v2-" + std::to_wstring(GetCurrentProcessId()) + L".bin");
    try {
        const std::string secret = "test-only-device-credential";
        saveCredential(path, secret);
        if (loadCredential(path) != secret) {
            throw std::runtime_error("DPAPI round trip failed");
        }
        bool overwriteRejected = false;
        try {
            saveCredential(path, "replacement");
        } catch (...) {
            overwriteRejected = true;
        }
        if (!overwriteRejected || loadCredential(path) != secret) {
            throw std::runtime_error("Existing identity was overwritten");
        }
        std::ifstream input(path, std::ios::binary);
        std::string encrypted((std::istreambuf_iterator<char>(input)), {});
        input.close();
        if (encrypted.find(secret) != std::string::npos) {
            throw std::runtime_error("Credential stored in cleartext");
        }

        // Test legacy v1 -> v2 entropy migration in-place.
        std::array<std::uint8_t, 32> entropy{};
        std::array<std::uint8_t, 32> wrongEntropy{};
        for (std::size_t i = 0; i < entropy.size(); ++i) {
            entropy[i] = static_cast<std::uint8_t>(0x31u + i);
            wrongEntropy[i] = static_cast<std::uint8_t>(0xA5u ^ i);
        }
        if (loadCredentialWithEntropy(path, entropy, /*migrateLegacy=*/true) != secret) {
            throw std::runtime_error("Legacy v1 to v2 migration failed");
        }
        {
            std::ifstream migratedIn(path, std::ios::binary);
            std::string migratedBytes((std::istreambuf_iterator<char>(migratedIn)), {});
            if (!migratedBytes.starts_with("UTC2")) {
                throw std::runtime_error("Migrated credential missing UTC2 header");
            }
        }
        bool unentropiedRejected = false;
        try {
            (void)loadCredential(path);
        } catch (...) {
            unentropiedRejected = true;
        }
        if (!unentropiedRejected) {
            throw std::runtime_error("Migrated v2 credential decrypted without entropy");
        }
        bool wrongEntropyRejected = false;
        try {
            (void)loadCredentialWithEntropy(path, wrongEntropy, false);
        } catch (...) {
            wrongEntropyRejected = true;
        }
        if (!wrongEntropyRejected) {
            throw std::runtime_error("Migrated v2 credential accepted wrong entropy");
        }
        if (loadCredentialWithEntropy(path, entropy, false) != secret) {
            throw std::runtime_error("Migrated v2 credential failed with matching entropy");
        }

        // Direct v2 creation and roundtrip.
        saveCredentialWithEntropy(isolatedPath, secret, entropy);
        if (loadCredentialWithEntropy(isolatedPath, entropy, false) != secret) {
            throw std::runtime_error("Direct v2 entropy credential roundtrip failed");
        }
        std::filesystem::remove(isolatedPath);

        std::ofstream damaged(path, std::ios::binary | std::ios::trunc);
        damaged << "not-a-dpapi-blob";
        damaged.close();
        bool tamperingRejected = false;
        try {
            (void)loadCredential(path);
        } catch (...) {
            tamperingRejected = true;
        }
        if (!tamperingRejected) {
            throw std::runtime_error("Tampered credential accepted");
        }
        std::filesystem::remove(path);
        std::cout << "Protected storage, entropy isolation, v1->v2 migration, overwrite prevention and tamper rejection passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        std::filesystem::remove(isolatedPath, ignored);
        std::cerr << error.what() << '\n';
        return 1;
    }
}
