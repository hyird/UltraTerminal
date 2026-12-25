#include "ultraterimal/protocol/stream.protocol.h"

#include <cstdint>
#include <cstring>

namespace ultraterimal::protocol {
tl::expected<StreamHeader, MessageError> encodeStreamHeader(std::size_t messageBytes, std::size_t maximum) {
    if (maximum == 0 || maximum > kMaximumMessageBytes || messageBytes > maximum) {
        return tl::unexpected(MessageError::kTooLarge);
    }
    if (messageBytes == 0) {
        return tl::unexpected(MessageError::kMalformed);
    }
    StreamHeader header{};
    for (std::size_t index = 0; index < header.size(); ++index) {
        header[index] = static_cast<std::byte>((messageBytes >> ((header.size() - index - 1) * 8)) & 0xff);
    }
    return header;
}
tl::expected<DecodedStreamHeader, MessageError> decodeStreamHeader(std::span<const std::byte, kStreamHeaderBytes> header, std::size_t maximum) {
    if (maximum == 0 || maximum > kMaximumMessageBytes) {
        return tl::unexpected(MessageError::kTooLarge);
    }
    std::uint32_t raw = 0;
    for (const auto byte : header) {
        raw = (raw << 8) | std::to_integer<std::uint32_t>(byte);
    }
    if (raw == 0) {
        return DecodedStreamHeader{.keepalive = true, .padded = false, .bodyBytes = 0};
    }
    if ((raw & kPaddedStreamHeaderBit) != 0) {
        const std::size_t wireBytes = raw & ~kPaddedStreamHeaderBit;
        if (wireBytes <= kStreamPadLengthBytes) {
            return tl::unexpected(MessageError::kMalformed);
        }
        if (wireBytes > maximum + kStreamPadLengthBytes + kMaximumStreamPadBytes) {
            return tl::unexpected(MessageError::kTooLarge);
        }
        return DecodedStreamHeader{.keepalive = false, .padded = true, .bodyBytes = wireBytes};
    }
    if (raw > maximum) {
        return tl::unexpected(MessageError::kTooLarge);
    }
    return DecodedStreamHeader{.keepalive = false, .padded = false, .bodyBytes = raw};
}
std::size_t quicDropWindowPadBytes(std::size_t payloadBytes) noexcept {
    if (payloadBytes < kQuicDropWindowPayloadMin || payloadBytes > kQuicDropWindowPayloadMax) {
        return 0;
    }
    const std::size_t baseBytes = kStreamHeaderBytes + kStreamPadLengthBytes + payloadBytes;
    return baseBytes < kQuicDropWindowTargetRecordBytes ? kQuicDropWindowTargetRecordBytes - baseBytes : 0;
}
tl::expected<std::string, MessageError> encodePaddedStreamRecord(std::string_view payload, std::size_t padBytes, std::size_t maximum) {
    if (maximum == 0 || maximum > kMaximumMessageBytes || payload.size() > maximum) {
        return tl::unexpected(MessageError::kTooLarge);
    }
    if (payload.empty()) {
        return tl::unexpected(MessageError::kMalformed);
    }
    if (padBytes > kMaximumStreamPadBytes) {
        return tl::unexpected(MessageError::kTooLarge);
    }
    const std::size_t wireBytes = kStreamPadLengthBytes + payload.size() + padBytes;
    if (wireBytes >= kPaddedStreamHeaderBit) {
        return tl::unexpected(MessageError::kTooLarge);
    }
    const std::uint32_t tagged = kPaddedStreamHeaderBit | static_cast<std::uint32_t>(wireBytes);
    std::string record(kStreamHeaderBytes + wireBytes, '\0');
    for (std::size_t index = 0; index < kStreamHeaderBytes; ++index) {
        record[index] = static_cast<char>((tagged >> ((kStreamHeaderBytes - index - 1) * 8)) & 0xffu);
    }
    record[kStreamHeaderBytes] = static_cast<char>((padBytes >> 8) & 0xffu);
    record[kStreamHeaderBytes + 1] = static_cast<char>(padBytes & 0xffu);
    std::memcpy(record.data() + kStreamHeaderBytes + kStreamPadLengthBytes, payload.data(), payload.size());
    return record;
}
tl::expected<std::size_t, MessageError> validatePaddedStreamPayloadSize(std::span<const std::byte> wireBody, std::size_t maximum) {
    if (maximum == 0 || maximum > kMaximumMessageBytes) {
        return tl::unexpected(MessageError::kTooLarge);
    }
    if (wireBody.size() <= kStreamPadLengthBytes) {
        return tl::unexpected(MessageError::kMalformed);
    }
    const std::size_t padBytes = (static_cast<std::size_t>(std::to_integer<std::uint8_t>(wireBody[0])) << 8) |
                                 std::to_integer<std::uint8_t>(wireBody[1]);
    if (padBytes > kMaximumStreamPadBytes) {
        return tl::unexpected(MessageError::kTooLarge);
    }
    if (padBytes >= wireBody.size() - kStreamPadLengthBytes) {
        return tl::unexpected(MessageError::kMalformed);
    }
    const std::size_t payloadBytes = wireBody.size() - kStreamPadLengthBytes - padBytes;
    if (payloadBytes > maximum) {
        return tl::unexpected(MessageError::kTooLarge);
    }
    return payloadBytes;
}
} // namespace ultraterimal::protocol
