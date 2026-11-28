#pragma once

#include <chrono>
#include <cstdio>
#include <format>
#include <string>
#include <string_view>

namespace ultraterimal::server::log {
namespace detail {
inline void writeLine(FILE* stream, std::string_view level, std::string_view body) {
    const auto now = std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now());
    auto line = std::format("[{:%Y-%m-%d %H:%M:%S}] [{}] {}\n", now, level, body);
    (void)std::fwrite(line.data(), 1, line.size(), stream);
    (void)std::fflush(stream);
}
} // namespace detail

template <typename... Args>
inline void info(std::format_string<Args...> fmt, Args&&... args) {
    detail::writeLine(stdout, "info", std::format(fmt, std::forward<Args>(args)...));
}

template <typename... Args>
inline void warn(std::format_string<Args...> fmt, Args&&... args) {
    detail::writeLine(stderr, "warn", std::format(fmt, std::forward<Args>(args)...));
}

template <typename... Args>
inline void error(std::format_string<Args...> fmt, Args&&... args) {
    detail::writeLine(stderr, "error", std::format(fmt, std::forward<Args>(args)...));
}
} // namespace ultraterimal::server::log
