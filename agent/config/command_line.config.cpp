#include "config/command_line.config.h"

#include <algorithm>
#include <array>
#include <optional>
#include <utility>

namespace ultraterimal::agent {
namespace {
std::uint32_t identifier(std::wstring_view text) {
    std::uint64_t value = 0;
    if (text.empty() || text.size() > 10) {
        return 0;
    }
    for (const auto digit : text) {
        if (digit < L'0' || digit > L'9') {
            return 0;
        }
        value = value * 10 + static_cast<unsigned>(digit - L'0');
        if (value >= 0xffffffff) {
            return 0;
        }
    }
    return static_cast<std::uint32_t>(value);
}

template <typename Char>
std::optional<Command> sharedCommand(std::span<const std::basic_string_view<Char>> arguments) {
    if (arguments.empty()) {
        return Command::kHelp;
    }
    if (arguments.size() > 2 || (arguments.size() == 2 && arguments[1].empty())) {
        return std::nullopt;
    }
    struct Option {
        std::string_view name;
        Command command;
        bool requiresPath = false;
    };
    constexpr auto commands = std::to_array<Option>({{"--help", Command::kHelp}, {"--version", Command::kVersion}, {"--apply-update", Command::kApplyUpdate}, {"--probe", Command::kProbe}, {"--service", Command::kService}, {"--install", Command::kInstall}, {"--uninstall", Command::kUninstall}, {"--start", Command::kStart}, {"--stop", Command::kStop}, {"--status", Command::kStatus}, {"--terminal-check", Command::kTerminalCheck}, {"--enroll", Command::kEnroll, true}, {"--connect", Command::kConnect, true}, {"--connection-check", Command::kConnectionCheck, true}});
    for (const auto& option : commands) {
        if (option.requiresPath == (arguments.size() == 2) && std::ranges::equal(option.name, arguments.front())) {
            return option.command;
        }
    }
    return std::nullopt;
}
} // namespace
tl::expected<CommandLine, std::wstring> parseCommandLine(std::span<const std::wstring_view> arguments) {
    if (const auto command = sharedCommand(arguments)) {
        CommandLine result;
        result.command = *command;
        if (arguments.size() == 2) {
            result.configPath = std::filesystem::path(arguments[1]);
        }
        return result;
    }
    if (arguments.size() == 7 && (arguments[0] == L"--desktop" || arguments[0] == L"--desktop-tool") && arguments[1] == L"--session" && arguments[3] == L"--pipe" && arguments[5] == L"--parent") {
        const auto session = identifier(arguments[2]), parent = identifier(arguments[6]);
        if (!session || !parent || arguments[4].empty() || arguments[4].size() > 128) {
            return tl::unexpected(L"Invalid desktop bootstrap identifiers.");
        }
        CommandLine options;
        options.command = arguments[0] == L"--desktop-tool" ? Command::kDesktopTool : Command::kDesktop;
        options.pipeName = arguments[4];
        options.windowsSession = session;
        options.parentProcess = parent;
        return options;
    }
    if (arguments.size() != 1) {
        return tl::unexpected(L"Expected exactly one command; use --help.");
    }
    constexpr std::array commands{
        std::pair{L"--install-login-provider", Command::kInstallLoginProvider}, std::pair{L"--remove-login-provider", Command::kRemoveLoginProvider},
        std::pair{L"--install-idd", Command::kInstallIdd}, std::pair{L"--remove-idd", Command::kRemoveIdd}};
    for (const auto& [name, command] : commands) {
        if (arguments.front() == name) {
            CommandLine result;
            result.command = command;
            return result;
        }
    }
    return tl::unexpected(L"Unknown command; use --help.");
}
tl::expected<CommandLine, std::string> parseCommandLine(std::span<const std::string_view> arguments) {
    const auto command = sharedCommand(arguments);
    if (!command) {
        return tl::unexpected(std::string(arguments.size() == 1 ? "Unknown command; use --help." : "Expected exactly one command; use --help."));
    }
    CommandLine result;
    result.command = *command;
    if (arguments.size() == 2) {
        result.configPath = std::filesystem::path(std::u8string(arguments[1].begin(), arguments[1].end()));
    }
    return result;
}
} // namespace ultraterimal::agent
