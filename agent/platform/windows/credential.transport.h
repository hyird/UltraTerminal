#pragma once
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>

namespace ultraterimal::agent {
// Current-account DPAPI scope: service credentials must be enrolled as its identity.
// When running inside the UltraterimalAgent service (with NT SERVICE\UltraterimalAgent SID),
// credentials are additionally isolated with a service-SID-only DPAPI entropy secret (v2 format)
// and legacy v1 blobs are migrated automatically on load.
void saveCredential(const std::filesystem::path& path, std::string_view value);
std::string loadCredential(const std::filesystem::path& path);

void saveCredentialWithEntropy(const std::filesystem::path& path, std::string_view value, std::span<const std::uint8_t> entropy);
std::string loadCredentialWithEntropy(const std::filesystem::path& path, std::span<const std::uint8_t> entropy, bool migrateLegacy = true);
} // namespace ultraterimal::agent
