#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <tl/expected.hpp>

#include <windows.h>

#include "ultraterimal/protocol/message.protocol.h"

struct ID3D11Device;
struct ID3D11Texture2D;
struct IMFMediaBuffer;
struct IMFAsyncCallback;

namespace ultraterimal::agent {
struct MediaEncoderConfig {
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t bitrate;
    std::uint32_t framesPerSecond;
};
struct MediaEncodedFrame {
    std::string bytes;
    std::uint64_t timestampMicroseconds;
    bool keyFrame;
};
struct MediaRateTargets {
    std::uint32_t meanBitrate;
    std::uint32_t maxBitrate;
    std::uint32_t bufferSizeBytes;
};
MediaRateTargets computeMediaRateTargets(std::uint32_t bitrate, std::uint32_t nominalFramesPerSecond, std::uint32_t framesPerSecond) noexcept;
// Thread-affine H.264 hardware adapter. Call only on an encoding worker.
// Media Foundation is optional and dynamically loaded. Startup failure throws;
// frame/rate failures return HRESULT and require recreating the encoder.
class MediaEncoder {
  public:
    explicit MediaEncoder(MediaEncoderConfig config, ID3D11Device* device = nullptr);
    ~MediaEncoder();
    MediaEncoder(const MediaEncoder&) = delete;
    MediaEncoder& operator=(const MediaEncoder&) = delete;
    tl::expected<MediaEncodedFrame, HRESULT> encode(std::span<const std::uint8_t> nv12, std::uint64_t timestampMicroseconds, bool forceKeyFrame);
    tl::expected<MediaEncodedFrame, HRESULT> encodeTexture(ID3D11Texture2D* bgra, std::uint64_t timestampMicroseconds, bool forceKeyFrame);
    bool gpu() const;
    tl::expected<void, HRESULT> setRate(std::uint32_t framesPerSecond, std::uint32_t bitrate);

  private:
    struct State;
    std::unique_ptr<State> state_;
    tl::expected<MediaEncodedFrame, HRESULT> encodeBuffer(IMFMediaBuffer* buffer, std::uint64_t timestampMicroseconds, bool forceKeyFrame, IMFAsyncCallback* released = nullptr);
};
} // namespace ultraterimal::agent
