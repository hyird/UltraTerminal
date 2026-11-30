#include "ultraterimal/protocol/stream.protocol.h"

#include <cstdint>

namespace ultraterimal::protocol {
std::expected<StreamHeader, MessageError> encodeStreamHeader(std::size_t messageBytes, std::size_t maximum) {
    if (maximum == 0 || maximum > kMaximumMessageBytes || messageBytes > maximum) {
        return std::unexpected(MessageError::kTooLarge);
    }
    if (messageBytes == 0) {
        return std::unexpected(MessageError::kMalformed);
    }
    StreamHeader header{};
    for (std::size_t index = 0; index < header.size(); ++index) {
        header[index] = static_cast<std::byte>((messageBytes >> ((header.size() - index - 1) * 8)) & 0xff);
    }
    return header;
}
std::expected<std::size_t, MessageError> decodeStreamHeader(std::span<const std::byte, kStreamHeaderBytes> header, std::size_t maximum) {
    std::uint32_t size = 0;
    for (const auto byte : header) {
        size = (size << 8) | std::to_integer<std::uint32_t>(byte);
    }
    if (maximum == 0 || maximum > kMaximumMessageBytes || size > maximum) {
        return std::unexpected(MessageError::kTooLarge);
    }
    if (size == 0) {
        return std::unexpected(MessageError::kMalformed);
    }
    return size;
}
} // namespace ultraterimal::protocol
