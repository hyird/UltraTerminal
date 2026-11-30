#include "avc.protocol.h"

#include <cstring>

#include <wels/codec_api.h>

#include "ultraterimal/protocol/message.protocol.h"

namespace ultraterimal::agent {
namespace {
std::size_t findNextStartCode(std::span<const std::uint8_t> bytes, std::size_t from) noexcept {
    const auto* begin = bytes.data();
    const std::size_t size = bytes.size();
    std::size_t pos = from;
    while (pos + 3 <= size) {
        const auto* zero = static_cast<const std::uint8_t*>(std::memchr(begin + pos, 0, size - pos - 2));
        if (!zero) {
            return size;
        }
        const auto idx = static_cast<std::size_t>(zero - begin);
        if (begin[idx + 1] == 0) {
            if (begin[idx + 2] == 1) {
                return idx;
            }
            if (idx + 4 <= size && begin[idx + 2] == 0 && begin[idx + 3] == 1) {
                return idx;
            }
        }
        pos = idx + 1;
    }
    return size;
}
} // namespace
std::expected<VideoFrameDescription, VideoEncodeError> describeAvcFrame(std::span<const std::uint8_t> bytes, const std::string& previousCodec) {
    if (bytes.empty() || bytes.size() > protocol::kMaximumMessageBytes - 1024) {
        return std::unexpected(VideoEncodeError::kFrameTooLarge);
    }
    const auto prefix = [&bytes](std::size_t at) -> std::size_t {
        if (at + 3 <= bytes.size() && bytes[at] == 0 && bytes[at + 1] == 0) {
            if (bytes[at + 2] == 1) {
                return 3;
            }
            if (at + 4 <= bytes.size() && bytes[at + 2] == 0 && bytes[at + 3] == 1) {
                return 4;
            }
        }
        return 0;
    };
    VideoFrameDescription description{previousCodec, false};
    bool sps = false, pps = false, slice = false, delta = false;
    for (std::size_t at = 0; at < bytes.size();) {
        const auto start = prefix(at);
        if (!start || at + start == bytes.size()) {
            return std::unexpected(VideoEncodeError::kCodecFailure);
        }
        const auto payload = at + start;
        const auto end = findNextStartCode(bytes, payload + 1);
        const auto type = bytes[payload] & 31;
        if ((bytes[payload] & 128) || !type || type >= 24) {
            return std::unexpected(VideoEncodeError::kCodecFailure);
        }
        if (type == 7) {
            if (end - payload < 4 || slice) {
                return std::unexpected(VideoEncodeError::kCodecFailure);
            }
            constexpr char hex[] = "0123456789ABCDEF";
            std::string codec = "avc1.";
            for (std::size_t i = 1; i < 4; ++i) {
                codec += hex[bytes[payload + i] >> 4];
                codec += hex[bytes[payload + i] & 15];
            }
            if (sps && codec != description.codec) {
                return std::unexpected(VideoEncodeError::kCodecFailure);
            }
            description.codec = std::move(codec);
            sps = true;
        } else if (type == 8) {
            if (end - payload < 2 || slice) {
                return std::unexpected(VideoEncodeError::kCodecFailure);
            }
            pps = true;
        } else if (type == 5 || type == 1) {
            slice = true;
            description.keyFrame |= type == 5;
            delta |= type == 1;
        }
        at = end;
    }
    if (!slice || description.codec.empty() || (description.keyFrame && (!sps || !pps || delta)) ||
        (!description.keyFrame && description.codec != previousCodec)) {
        return std::unexpected(VideoEncodeError::kCodecFailure);
    }
    return description;
}

bool verifyAvcBaseline(std::string_view bytes, std::uint32_t width, std::uint32_t height) {
    if (bytes.empty() || bytes.size() > protocol::kMaximumMessageBytes - 1024 || !width || !height) {
        return false;
    }
    ISVCDecoder* raw = nullptr;
    if (WelsCreateDecoder(&raw) != 0 || !raw) {
        return false;
    }
    struct DecoderOwner {
        ISVCDecoder* decoder;
        ~DecoderOwner() {
            decoder->Uninitialize();
            WelsDestroyDecoder(decoder);
        }
    } owner{raw};
    SDecodingParam config{};
    config.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_AVC;
    config.eEcActiveIdc = ERROR_CON_DISABLE;
    if (raw->Initialize(&config) != 0) {
        return false;
    }
    unsigned char* planes[3]{};
    SBufferInfo info{};
    const auto status = raw->DecodeFrameNoDelay(reinterpret_cast<const unsigned char*>(bytes.data()), static_cast<int>(bytes.size()), planes, &info);
    return status == dsErrorFree && info.iBufferStatus == 1 && info.UsrData.sSystemBuffer.iWidth == static_cast<int>(width) &&
           info.UsrData.sSystemBuffer.iHeight == static_cast<int>(height);
}
} // namespace ultraterimal::agent
