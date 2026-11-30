#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace ultraterimal::agent {

// Minimum Windows build required by ultraterimal_idd.inf (Windows 10 1903 / Server 2022+).
// Earlier Windows 10 builds (1607-1809 / Server 2016-2019) enforce a Microsoft-root signature
// restriction on non-USB software IDD devices inside IddCx.dll and are not supported.
inline constexpr std::uint32_t kMinIddWindowsMajor = 10u;
inline constexpr std::uint32_t kMinIddWindowsBuild = 18362u;

// Returns whether the Windows version satisfies ultraterimal_idd.inf requirements.
bool isSupportedIddWindowsVersion(std::uint32_t majorVersion, std::uint32_t buildNumber) noexcept;

// Extracts the dotted driver version from the [Version] DriverVer directive of an INF file.
std::optional<std::wstring> parseInfDriverVersion(std::string_view infContent) noexcept;

// Installs or updates the Ultraterimal IDD virtual display driver package.
// When forceUpdate is false, skips reinstallation only if a healthy, started
// Root\UltraterimalIdd device is already running the exact version from ultraterimal_idd.inf.
void installIddDriver(const std::filesystem::path& iddDirectory, bool forceUpdate = true);

// Removes the Root\UltraterimalIdd virtual display device if present.
void removeIddDriver();

} // namespace ultraterimal::agent
