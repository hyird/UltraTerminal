#pragma once

#include <tl/expected.hpp>

namespace ultraterimal::server {
enum class DispatchError {
    kQueueFull,   // Definitely rejected before execution.
    kStopping,    // The target no longer admits jobs.
    kInterrupted, // Admission succeeded but the outcome was not observed.
    kUnavailable, // The owner confirmed a missing connection or capability.
    kNoResponse,  // The Agent did not supply a usable response.
};
template <typename T>
using DispatchResult = tl::expected<T, DispatchError>;
} // namespace ultraterimal::server
