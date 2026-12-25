#pragma once
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <tl/expected.hpp>

#include "ultraterimal/protocol/message.protocol.h"

namespace ultraterimal::protocol {
inline constexpr std::size_t kMaximumNativeHandshakeBytes = 4096;
tl::expected<wire::NativeConnect, MessageError> decodeNativeConnect(std::string_view bytes);
tl::expected<wire::NativeAccepted, MessageError> decodeNativeAccepted(std::string_view bytes, bool enrollment);
} // namespace ultraterimal::protocol
