#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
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
inline constexpr StreamHeader kKeepaliveStreamHeader{};
inline constexpr std::uint32_t kPaddedStreamHeaderBit = 0x80000000u;
inline constexpr std::size_t kStreamPadLengthBytes = 2;
inline constexpr std::size_t kMaximumStreamPadBytes = 512;
// Avoid typical UDP middlebox drop windows (IP total [340, 560]) inside AEAD.
inline constexpr std::size_t kQuicDropWindowPayloadMin = 260;
inline constexpr std::size_t kQuicDropWindowPayloadMax = 556;
inline constexpr std::size_t kQuicDropWindowTargetRecordBytes = 564;

struct DecodedStreamHeader {
    bool keepalive = false;
    bool padded = false;
    std::size_t bodyBytes = 0;
};

tl::expected<StreamHeader, MessageError> encodeStreamHeader(std::size_t messageBytes, std::size_t maximum = kMaximumMessageBytes);
tl::expected<DecodedStreamHeader, MessageError> decodeStreamHeader(std::span<const std::byte, kStreamHeaderBytes> header, std::size_t maximum = kMaximumMessageBytes);
std::size_t quicDropWindowPadBytes(std::size_t payloadBytes) noexcept;
tl::expected<std::string, MessageError> encodePaddedStreamRecord(std::string_view payload, std::size_t padBytes, std::size_t maximum = kMaximumMessageBytes);
tl::expected<std::size_t, MessageError> validatePaddedStreamPayloadSize(std::span<const std::byte> wireBody, std::size_t maximum = kMaximumMessageBytes);
} // namespace ultraterimal::protocol
