#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <tl/expected.hpp>

#include "video.types.h"

namespace ultraterimal::agent {
// Validate Annex B framing and independently decodable IDRs; codec is derived
// from SPS bytes, never assumed from the encoder's requested profile.
tl::expected<VideoFrameDescription, VideoEncodeError> describeAvcFrame(std::span<const std::uint8_t> bytes, const std::string& previousCodec);
inline tl::expected<VideoFrameDescription, VideoEncodeError> describeAvcFrame(std::string_view bytes, const std::string& previousCodec) {
    return describeAvcFrame(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()), previousCodec);
}
bool verifyAvcBaseline(std::string_view bytes, std::uint32_t width, std::uint32_t height);
} // namespace ultraterimal::agent
