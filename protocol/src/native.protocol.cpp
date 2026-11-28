#include "ultraterimal/protocol/native.protocol.h"

namespace ultraterimal::protocol {
std::expected<wire::NativeConnect, MessageError> decodeNativeConnect(std::string_view bytes) {
    auto parsed = parseBoundedProto<wire::NativeConnect>(bytes, kMaximumNativeHandshakeBytes, true);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    auto& request = *parsed;
    if (request.protocol_version() != kVersion) {
        return std::unexpected(MessageError::kVersion);
    }
    if (request.purpose() == wire::NativeConnect::ENROLLMENT) {
        if (!request.credential().empty() || !validHexToken64(request.enrollment_code()) || request.device_name().empty() || request.device_name().size() > 128 || request.device_name().find('\0') != std::string::npos) {
            return std::unexpected(MessageError::kInvalidField);
        }
    } else if (request.purpose() == wire::NativeConnect::CONTROL || request.purpose() == wire::NativeConnect::DESKTOP_CHANNEL || request.purpose() == wire::NativeConnect::AGENT_UPDATE || request.purpose() == wire::NativeConnect::FILE_TRANSFER || request.purpose() == wire::NativeConnect::TERMINAL_CHANNEL || request.purpose() == wire::NativeConnect::DESKTOP_SNAPSHOT) {
        if (!validHexToken64(request.credential()) || !request.enrollment_code().empty() || !request.device_name().empty()) {
            return std::unexpected(MessageError::kInvalidField);
        }
    } else {
        return std::unexpected(MessageError::kInvalidField);
    }
    return parsed;
}
std::expected<wire::NativeAccepted, MessageError> decodeNativeAccepted(std::string_view bytes, bool enrollment) {
    auto parsed = parseBoundedProto<wire::NativeAccepted>(bytes, kMaximumNativeHandshakeBytes, true);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    auto& response = *parsed;
    if (response.protocol_version() != kVersion) {
        return std::unexpected(MessageError::kVersion);
    }
    const auto& id = response.device_id();
    if ((!response.accepted() && (!id.empty() || !response.credential().empty())) ||
        (response.accepted() && (!validIdentifier(id) ||
                                 (enrollment ? !validHexToken64(response.credential()) : !response.credential().empty())))) {
        return std::unexpected(MessageError::kInvalidField);
    }
    return parsed;
}
} // namespace ultraterimal::protocol
