#pragma once
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include <google/protobuf/io/coded_stream.h>

#include "schemas/session.pb.h"

namespace ultraterimal::protocol {
inline constexpr unsigned kVersion = 1;
inline constexpr std::size_t kMaximumMessageBytes = 16 * 1024 * 1024;
inline constexpr std::size_t kMaximumControlBytes = 64 * 1024;
inline constexpr int kMaximumProtoRecursionDepth = 32;
inline constexpr std::uint32_t kMaximumTerminalColumns = 1000;
inline constexpr std::uint32_t kMaximumTerminalRows = 500;
inline constexpr std::size_t kMaximumInputTextBytes = 512;
enum class MessageError { kTooLarge,
                          kMalformed,
                          kVersion,
                          kMissingBody,
                          kInvalidField };
template <typename Message>
std::expected<Message, MessageError> parseBoundedProto(std::string_view bytes, std::size_t maximumBytes, bool rejectEmpty = true) {
    if (maximumBytes == 0 || maximumBytes > kMaximumMessageBytes) {
        return std::unexpected(MessageError::kTooLarge);
    }
    if (bytes.size() > maximumBytes) {
        return std::unexpected(MessageError::kTooLarge);
    }
    if (rejectEmpty && bytes.empty()) {
        return std::unexpected(MessageError::kMalformed);
    }
    google::protobuf::io::CodedInputStream input(reinterpret_cast<const std::uint8_t*>(bytes.data()), static_cast<int>(bytes.size()));
    input.SetTotalBytesLimit(static_cast<int>(maximumBytes));
    input.SetRecursionLimit(kMaximumProtoRecursionDepth);
    Message message;
    if (!message.ParseFromCodedStream(&input) || !input.ConsumedEntireMessage()) {
        return std::unexpected(MessageError::kMalformed);
    }
    return message;
}
bool validIdentifier(std::string_view value) noexcept;
bool validHexToken64(std::string_view value) noexcept;
std::expected<void, MessageError> validateMessage(const wire::Envelope& message);
std::expected<void, MessageError> validateInputEvent(const wire::InputEvent& input);
struct RelayEnvelope {
    wire::Envelope message;
    std::size_t omittedPayloadBytes = 0;
};
std::expected<wire::Envelope, MessageError> decodeMessage(std::string_view bytes);
std::expected<RelayEnvelope, MessageError> decodeMessageForRelay(std::string_view bytes);
std::expected<std::string, MessageError> encodeMessage(const wire::Envelope& message);
std::expected<std::string, MessageError> encodeMessageValidated(const wire::Envelope& message);
std::expected<std::string, MessageError> encodeFramedMessageValidated(const wire::Envelope& message, std::size_t maximum = kMaximumMessageBytes);
bool purposeMatches(wire::SessionKind kind, wire::ChannelPurpose purpose) noexcept;
} // namespace ultraterimal::protocol
