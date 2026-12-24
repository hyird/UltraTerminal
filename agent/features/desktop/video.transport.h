#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <tl/expected.hpp>
#include <vector>

#include "video.types.h"
#include "video_color.protocol.h"

struct ID3D11Device;
struct ID3D11Texture2D;

namespace ultraterimal::agent {
struct VideoBackendFrame {
    std::string bytes;
    std::string codec;
    std::uint64_t timestampMicroseconds = 0;
    bool keyFrame = false;
};
enum class VideoBackendKind { kHardwareGpu,
                              kHardwareCpu,
                              kSoftware };
class VideoEncoderBackend {
  public:
    virtual ~VideoEncoderBackend() = default;
    virtual VideoBackendKind kind() const noexcept = 0;
    virtual std::optional<VideoPixelFormat> preferredPixelFormat() const noexcept = 0;
    virtual bool setRate(std::uint32_t framesPerSecond, std::uint32_t bitrate) = 0;
    virtual tl::expected<VideoBackendFrame, VideoEncodeError> encodeTexture(ID3D11Texture2D* bgra, std::uint64_t timestampMicroseconds, bool forceKeyFrame) = 0;
    virtual tl::expected<VideoBackendFrame, VideoEncodeError> encodeYuv(std::span<const std::uint8_t> yuv, VideoPixelFormat format, std::uint64_t timestampMicroseconds, bool forceKeyFrame) = 0;
    virtual tl::expected<VideoBackendFrame, VideoEncodeError> encodeBgra(std::span<const std::uint8_t> bgra, std::size_t stride, std::uint64_t timestampMicroseconds, bool forceKeyFrame) = 0;
};
using VideoBackendFactory = std::function<std::unique_ptr<VideoEncoderBackend>(const VideoEncoderConfig&, ID3D11Device*)>;
VideoBackendFactory defaultSoftwareVideoBackendFactory();

// Owns encoder selection and failover on one encoding worker. A failed hardware
// family falls back to H.264, then software; the failed family is not retried.
class VideoEncoder {
  public:
    explicit VideoEncoder(VideoEncoderConfig config, ID3D11Device* device = nullptr);
    VideoEncoder(VideoEncoderConfig config, std::vector<VideoBackendFactory> hardwareFactories, VideoBackendFactory softwareFactory, ID3D11Device* device = nullptr);
    ~VideoEncoder();
    VideoEncoder(const VideoEncoder&) = delete;
    VideoEncoder& operator=(const VideoEncoder&) = delete;
    void setRate(std::uint32_t framesPerSecond, std::uint32_t bitrate);
    bool hardware() const;
    bool gpu() const;
    std::optional<VideoPixelFormat> preferredPixelFormat() const;
    tl::expected<EncodedVideoFrame, VideoEncodeError> encodeTexture(ID3D11Texture2D* bgra, std::uint64_t timestampMicroseconds, bool forceKeyFrame = false);
    tl::expected<EncodedVideoFrame, VideoEncodeError> encodePreconverted(std::span<const std::uint8_t> bgra, std::size_t stride, std::span<const std::uint8_t> yuv, VideoPixelFormat format, std::uint64_t timestampMicroseconds, bool forceKeyFrame = false);
    tl::expected<EncodedVideoFrame, VideoEncodeError> encode(std::span<const std::uint8_t> bgra, std::size_t stride, std::uint64_t timestampMicroseconds, bool forceKeyFrame = false);

  private:
    struct State;
    std::unique_ptr<State> state_;
};
} // namespace ultraterimal::agent
