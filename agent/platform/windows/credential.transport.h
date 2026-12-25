#pragma once
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>

namespace ultraterimal::agent {
// Current-account DPAPI scope: service credentials must be enrolled as its identity.
// When running inside the UltraterimalAgent service (with NT SERVICE\UltraterimalAgent SID),
// credentials are additionally isolated with a service-SID-only DPAPI entropy secret (UTC2 format).
void saveCredential(const std::filesystem::path& path, std::string_view value);
void saveEnrolledCredential(const std::filesystem::path& path, std::string_view value);
std::string loadCredential(const std::filesystem::path& path);

void saveCredentialWithEntropy(const std::filesystem::path& path, std::string_view value, std::span<const std::uint8_t> entropy);
std::string loadCredentialWithEntropy(const std::filesystem::path& path, std::span<const std::uint8_t> entropy);
} // namespace ultraterimal::agent
