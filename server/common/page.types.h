#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace ultraterimal::server {
inline constexpr std::size_t kPageSize = 128;

template <typename T>
struct IdPage {
    std::vector<T> items;
    std::optional<std::string> nextCursor;
};
} // namespace ultraterimal::server
