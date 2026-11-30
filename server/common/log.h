#pragma once

#include <chrono>
#include <cstdio>
#include <format>
#include <string>
#include <string_view>

namespace ultraterimal::server::log {
namespace detail {
inline std::string formatLine(std::string_view level, std::string_view body) {
    const auto now = std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now());
    return std::format("[{:%Y-%m-%d %H:%M:%S}] [{}] {}\n", now, level, body);
}
inline void writeBlock(FILE* stream, std::string_view bytes) {
    if (!bytes.empty()) {
        (void)std::fwrite(bytes.data(), 1, bytes.size(), stream);
        (void)std::fflush(stream);
    }
}
inline void writeLine(FILE* stream, std::string_view level, std::string_view body) {
    const auto line = formatLine(level, body);
    writeBlock(stream, line);
}
} // namespace detail

class InfoBatch {
  public:
    InfoBatch() { buffer_.reserve(4096); }
    template <typename... Args>
    void append(std::format_string<Args...> fmt, Args&&... args) {
        buffer_ += detail::formatLine("info", std::format(fmt, std::forward<Args>(args)...));
    }
    void flush() {
        detail::writeBlock(stdout, buffer_);
        buffer_.clear();
    }

  private:
    std::string buffer_;
};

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
