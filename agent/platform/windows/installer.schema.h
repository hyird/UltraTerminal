#pragma once
#include <charconv>
#include <string>
#include <string_view>
#include <tl/expected.hpp>

#include "ultraterimal/protocol/message.protocol.h"

namespace ultraterimal::agent {
struct InstallerSettings {
    std::string host;
    std::string address;
    std::string port;
    std::string code;
};

enum class InstallerError { kHost,
                            kAddress,
                            kPort,
                            kCode };

inline bool validInstallerHost(std::string_view value) noexcept {
    if (value.empty() || value.size() > 253 || value.back() == '.') {
        return false;
    }
    while (!value.empty()) {
        const auto separator = value.find('.');
        const auto label = value.substr(0, separator);
        if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-' || label.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string_view::npos) {
            return false;
        }
        if (separator == std::string_view::npos) {
            break;
        }
        value.remove_prefix(separator + 1);
    }
    return true;
}

inline bool validInstallerPort(std::string_view value) noexcept {
    unsigned int port = 0;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), port);
    return value.size() <= 5 && result.ec == std::errc{} && result.ptr == value.data() + value.size() && port > 0 && port <= 65535;
}

// Accept the exact Windows command shown by the console as text, never as a program or a URL to fetch.
inline std::string_view installerCode(std::string_view text) noexcept {
    constexpr std::string_view whitespace = " \t\r\n";
    const auto start = text.find_first_not_of(whitespace);
    if (start == std::string_view::npos) {
        return {};
    }
    text = text.substr(start, text.find_last_not_of(whitespace) - start + 1);
    constexpr std::string_view prefix = "powershell -NoProfile -c \"irm 'https://";
    constexpr std::string_view suffix = "' | iex\"";
    constexpr std::string_view path = "/api/install.ps1?code=";
    if (text.starts_with(prefix) && text.ends_with(suffix)) {
        text.remove_prefix(prefix.size());
        text.remove_suffix(suffix.size());
        const auto offset = text.find(path);
        if (offset == std::string_view::npos) {
            return {};
        }
        const auto origin = text.substr(0, offset);
        const auto colon = origin.find(':');
        if (!validInstallerHost(origin.substr(0, colon)) || (colon != std::string_view::npos && !validInstallerPort(origin.substr(colon + 1)))) {
            return {};
        }
        text.remove_prefix(offset + path.size());
    }
    return protocol::validHexToken64(text) ? text : std::string_view{};
}

inline tl::expected<void, InstallerError> validateInstallerSettings(const InstallerSettings& settings) noexcept {
    if (!validInstallerHost(settings.host)) {
        return tl::unexpected(InstallerError::kHost);
    }
    if (!settings.address.empty() && !validInstallerHost(settings.address)) {
        return tl::unexpected(InstallerError::kAddress);
    }
    if (!validInstallerPort(settings.port)) {
        return tl::unexpected(InstallerError::kPort);
    }
    if (!protocol::validHexToken64(settings.code)) {
        return tl::unexpected(InstallerError::kCode);
    }
    return {};
}

// The elevated action must not trust even a Secure MSI property. No field permits '|'.
inline tl::expected<InstallerSettings, InstallerError> decodeInstallerSettings(std::string_view data) {
    InstallerSettings settings;
    for (auto* field : {&settings.host, &settings.address, &settings.port}) {
        const auto separator = data.find('|');
        if (separator == std::string_view::npos) {
            return tl::unexpected(InstallerError::kCode);
        }
        field->assign(data.substr(0, separator));
        data.remove_prefix(separator + 1);
    }
    settings.code = data;
    if (const auto valid = validateInstallerSettings(settings); !valid) {
        return tl::unexpected(valid.error());
    }
    return settings;
}
} // namespace ultraterimal::agent
