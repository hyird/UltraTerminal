#pragma once

#include <array>
#include <cstddef>
#include <span>
#include <tl/expected.hpp>

#include "ultraterimal/protocol/message.protocol.h"

namespace ultraterimal::protocol {
// Used inside authenticated QUIC streams and TLS/TCP only, never raw UDP.
inline constexpr std::size_t kStreamHeaderBytes = 4;
inline constexpr char kNativeAlpn[] = "ultraterimal/1";
inline constexpr std::array<unsigned char, sizeof(kNativeAlpn)> kNativeAlpnWire{
    14, 'u', 'l', 't', 'r', 'a', 't', 'e', 'r', 'i', 'm', 'a', 'l', '/', '1'};
static_assert(sizeof(kNativeAlpn) - 1 == 14);
using StreamHeader = std::array<std::byte, kStreamHeaderBytes>;
tl::expected<StreamHeader, MessageError> encodeStreamHeader(std::size_t messageBytes, std::size_t maximum = kMaximumMessageBytes);
tl::expected<std::size_t, MessageError> decodeStreamHeader(std::span<const std::byte, kStreamHeaderBytes> header, std::size_t maximum = kMaximumMessageBytes);
} // namespace ultraterimal::protocol
