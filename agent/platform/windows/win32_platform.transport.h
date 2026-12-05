#pragma once

#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <windows.h>

namespace ultraterimal::agent {
class ScopedDpiContext {
  public:
    ScopedDpiContext() noexcept {
        static const auto context = IsValidDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)
                                        ? DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
                                        : DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE;
        if (AreDpiAwarenessContextsEqual(GetThreadDpiAwarenessContext(), context)) {
            alreadyAware_ = true;
            return;
        }
        previous_ = SetThreadDpiAwarenessContext(context);
    }
    ~ScopedDpiContext() {
        if (previous_) {
            SetThreadDpiAwarenessContext(previous_);
        }
    }
    ScopedDpiContext(const ScopedDpiContext&) = delete;
    ScopedDpiContext& operator=(const ScopedDpiContext&) = delete;
    ScopedDpiContext(ScopedDpiContext&& other) noexcept
        : previous_(std::exchange(other.previous_, nullptr)),
          alreadyAware_(std::exchange(other.alreadyAware_, false)) {}
    ScopedDpiContext& operator=(ScopedDpiContext&&) = delete;

    [[nodiscard]] bool valid() const noexcept { return alreadyAware_ || previous_ != nullptr; }

  private:
    DPI_AWARENESS_CONTEXT previous_ = nullptr;
    bool alreadyAware_ = false;
};

[[nodiscard]] inline std::optional<std::wstring> tryUtf8ToWide(std::string_view utf8) {
    if (utf8.empty()) {
        return std::wstring{};
    }
    if (utf8.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        return std::nullopt;
    }
    const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return std::nullopt;
    }
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed) != needed) {
        return std::nullopt;
    }
    return out;
}

[[nodiscard]] inline std::optional<std::string> tryWideToUtf8(std::wstring_view wide, DWORD flags = 0) {
    if (wide.empty()) {
        return std::string{};
    }
    if (wide.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        return std::nullopt;
    }
    const int needed = WideCharToMultiByte(CP_UTF8, flags, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return std::nullopt;
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    if (WideCharToMultiByte(CP_UTF8, flags, wide.data(), static_cast<int>(wide.size()), out.data(), needed, nullptr, nullptr) != needed) {
        return std::nullopt;
    }
    return out;
}
} // namespace ultraterimal::agent
