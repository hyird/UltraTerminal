#include "video.transport.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>

#include "avc.protocol.h"
#include "platform/windows/media_encoder.transport.h"
#include "software_video.transport.h"
#include "video_color.protocol.h"

namespace ultraterimal::agent {
namespace {
class MediaVideoBackend final : public VideoEncoderBackend {
  public:
    MediaVideoBackend(const VideoEncoderConfig& config, ID3D11Device* device)
        : config_(config),
          encoder_({config.width, config.height, config.bitrate, config.framesPerSecond}, device) {}

    VideoBackendKind kind() const noexcept override {
        return encoder_.gpu() ? VideoBackendKind::kHardwareGpu : VideoBackendKind::kHardwareCpu;
    }
    std::optional<VideoPixelFormat> preferredPixelFormat() const noexcept override {
        return encoder_.gpu() ? std::nullopt : std::optional(VideoPixelFormat::kNv12);
    }
    bool setRate(std::uint32_t framesPerSecond, std::uint32_t bitrate) override {
        return encoder_.setRate(framesPerSecond, bitrate).has_value();
    }
    std::expected<VideoBackendFrame, VideoEncodeError> encodeTexture(ID3D11Texture2D* bgra, std::uint64_t timestampMicroseconds, bool forceKeyFrame) override {
        auto encoded = encoder_.encodeTexture(bgra, timestampMicroseconds, forceKeyFrame);
        if (!encoded) {
            return std::unexpected(VideoEncodeError::kGpuUnavailable);
        }
        return VideoBackendFrame{std::move(encoded->bytes), {}, encoded->timestampMicroseconds, encoded->keyFrame};
    }
    std::expected<VideoBackendFrame, VideoEncodeError> encodeYuv(std::span<const std::uint8_t> yuv, VideoPixelFormat format, std::uint64_t timestampMicroseconds, bool forceKeyFrame) override {
        if (encoder_.gpu() || format != VideoPixelFormat::kNv12) {
            return std::unexpected(VideoEncodeError::kInvalidPixels);
        }
        auto encoded = encoder_.encode(yuv, timestampMicroseconds, forceKeyFrame);
        if (!encoded) {
            return std::unexpected(VideoEncodeError::kCodecFailure);
        }
        return VideoBackendFrame{std::move(encoded->bytes), {}, encoded->timestampMicroseconds, encoded->keyFrame};
    }
    std::expected<VideoBackendFrame, VideoEncodeError> encodeBgra(std::span<const std::uint8_t> bgra, std::size_t stride, std::uint64_t timestampMicroseconds, bool forceKeyFrame) override {
        if (encoder_.gpu()) {
            return std::unexpected(VideoEncodeError::kGpuUnavailable);
        }
        const auto yuvBytes = static_cast<std::size_t>(config_.width) * config_.height * 3 / 2;
        nv12_.resize(yuvBytes);
        if (!convertVideoPixels(bgra, stride, config_.width, config_.height, VideoPixelFormat::kNv12, nv12_)) {
            return std::unexpected(VideoEncodeError::kInvalidPixels);
        }
        return encodeYuv(nv12_, VideoPixelFormat::kNv12, timestampMicroseconds, forceKeyFrame);
    }

  private:
    VideoEncoderConfig config_;
    MediaEncoder encoder_;
    std::vector<std::uint8_t> nv12_;
};

class SoftwareVideoBackend final : public VideoEncoderBackend {
  public:
    explicit SoftwareVideoBackend(const VideoEncoderConfig& config)
        : config_(config), encoder_(config) {}

    VideoBackendKind kind() const noexcept override { return VideoBackendKind::kSoftware; }
    std::optional<VideoPixelFormat> preferredPixelFormat() const noexcept override {
        return VideoPixelFormat::kI420;
    }
    bool setRate(std::uint32_t framesPerSecond, std::uint32_t bitrate) override {
        encoder_.setRate(framesPerSecond, bitrate);
        return true;
    }
    std::expected<VideoBackendFrame, VideoEncodeError> encodeTexture(ID3D11Texture2D*, std::uint64_t, bool) override {
        return std::unexpected(VideoEncodeError::kGpuUnavailable);
    }
    std::expected<VideoBackendFrame, VideoEncodeError> encodeYuv(std::span<const std::uint8_t> yuv, VideoPixelFormat format, std::uint64_t timestampMicroseconds, bool forceKeyFrame) override {
        std::expected<EncodedVideoFrame, VideoEncodeError> encoded = std::unexpected(VideoEncodeError::kInvalidPixels);
        if (format == VideoPixelFormat::kI420) {
            encoded = encoder_.encodeI420(yuv, timestampMicroseconds, forceKeyFrame);
        } else if (format == VideoPixelFormat::kNv12) {
            const auto pixels = static_cast<std::size_t>(config_.width) * config_.height;
            const auto yuvBytes = pixels * 3 / 2;
            if (yuv.size() < yuvBytes) {
                return std::unexpected(VideoEncodeError::kInvalidPixels);
            }
            i420_.resize(yuvBytes);
            std::memcpy(i420_.data(), yuv.data(), pixels);
            const auto chromaCount = pixels / 4;
            const auto* uv = yuv.data() + pixels;
            auto* u = i420_.data() + pixels;
            auto* v = u + chromaCount;
            for (std::size_t i = 0; i < chromaCount; ++i) {
                u[i] = uv[i * 2];
                v[i] = uv[i * 2 + 1];
            }
            encoded = encoder_.encodeI420(i420_, timestampMicroseconds, forceKeyFrame);
        } else {
            return std::unexpected(VideoEncodeError::kInvalidPixels);
        }
        if (!encoded) {
            return std::unexpected(encoded.error());
        }
        return VideoBackendFrame{std::move(encoded->annexB), std::move(encoded->codec), encoded->timestampMicroseconds, encoded->keyFrame};
    }
    std::expected<VideoBackendFrame, VideoEncodeError> encodeBgra(std::span<const std::uint8_t> bgra, std::size_t stride, std::uint64_t timestampMicroseconds, bool forceKeyFrame) override {
        auto encoded = encoder_.encode(bgra, stride, timestampMicroseconds, forceKeyFrame);
        if (!encoded) {
            return std::unexpected(encoded.error());
        }
        return VideoBackendFrame{std::move(encoded->annexB), std::move(encoded->codec), encoded->timestampMicroseconds, encoded->keyFrame};
    }

  private:
    VideoEncoderConfig config_;
    SoftwareVideoEncoder encoder_;
    std::vector<std::uint8_t> i420_;
};

std::vector<VideoBackendFactory> defaultHardwareFactories(ID3D11Device* device) {
    std::vector<VideoBackendFactory> factories;
    if (device) {
        factories.push_back([](const VideoEncoderConfig& config, ID3D11Device* gpuDevice) -> std::unique_ptr<VideoEncoderBackend> {
            return std::make_unique<MediaVideoBackend>(config, gpuDevice);
        });
    }
    factories.push_back([](const VideoEncoderConfig& config, ID3D11Device*) -> std::unique_ptr<VideoEncoderBackend> {
        return std::make_unique<MediaVideoBackend>(config, nullptr);
    });
    return factories;
}
} // namespace

VideoBackendFactory defaultSoftwareVideoBackendFactory() {
    return [](const VideoEncoderConfig& config, ID3D11Device*) -> std::unique_ptr<VideoEncoderBackend> {
        return std::make_unique<SoftwareVideoBackend>(config);
    };
}

struct VideoEncoder::State {
    VideoEncoderConfig config;
    std::vector<VideoBackendFactory> hardwareFactories;
    VideoBackendFactory softwareFactory;
    std::unique_ptr<VideoEncoderBackend> active;
    std::size_t activeHardwareFactory = 0;
    std::vector<std::uint8_t> scratch;
    std::optional<std::uint64_t> lastTimestamp;
    std::string codec;
    bool baselinePending = false;
    bool hardwareValidated = false;
    bool refreshRebuilt = false;
    ID3D11Device* device = nullptr; // Capture owns it until this encoder is destroyed.

    bool hardware() const noexcept {
        return active && active->kind() != VideoBackendKind::kSoftware;
    }
    bool gpu() const noexcept {
        return active && active->kind() == VideoBackendKind::kHardwareGpu;
    }

    bool initializeHardware() {
        active.reset();
        hardwareValidated = false;
        for (std::size_t index = 0; index < hardwareFactories.size(); ++index) {
            if (!hardwareFactories[index]) {
                continue;
            }
            try {
                if (auto backend = hardwareFactories[index](config, device)) {
                    active = std::move(backend);
                    activeHardwareFactory = index;
                    return true;
                }
            } catch (const std::runtime_error&) {
            }
        }
        return false;
    }

    bool rebuildActiveHardware() {
        if (activeHardwareFactory >= hardwareFactories.size() || !hardwareFactories[activeHardwareFactory]) {
            return false;
        }
        active.reset();
        hardwareValidated = false;
        try {
            if (auto backend = hardwareFactories[activeHardwareFactory](config, device)) {
                active = std::move(backend);
                return true;
            }
        } catch (const std::runtime_error&) {
        }
        return false;
    }

    void fallbackToSoftware() {
        active.reset();
        hardwareValidated = false;
        active = softwareFactory(config, nullptr);
        if (!active) {
            throw std::runtime_error("Software video backend unavailable");
        }
        std::vector<std::uint8_t>().swap(scratch);
        baselinePending = !codec.empty();
    }

    std::optional<EncodedVideoFrame> acceptHardware(std::expected<VideoBackendFrame, VideoEncodeError> result, std::uint64_t timestamp, bool keyRequired) {
        if (result && result->timestampMicroseconds == timestamp) {
            auto description = describeAvcFrame(result->bytes, codec);
            const bool needsValidation = !hardwareValidated || keyRequired || (description && codec != description->codec);
            if (description && description->keyFrame == result->keyFrame && (!keyRequired || description->keyFrame) &&
                (!needsValidation || (description->keyFrame && verifyAvcBaseline(result->bytes, config.width, config.height)))) {
                hardwareValidated = true;
                const bool changed = baselinePending || (!codec.empty() && codec != description->codec);
                baselinePending = false;
                codec = description->codec;
                lastTimestamp = timestamp;
                return EncodedVideoFrame{std::move(result->bytes), codec, timestamp, description->keyFrame, changed};
            }
        }
        return std::nullopt;
    }
};

VideoEncoder::VideoEncoder(VideoEncoderConfig config, ID3D11Device* device)
    : VideoEncoder(config, defaultHardwareFactories(device), defaultSoftwareVideoBackendFactory(), device) {}

VideoEncoder::VideoEncoder(VideoEncoderConfig config, std::vector<VideoBackendFactory> hardwareFactories, VideoBackendFactory softwareFactory, ID3D11Device* device)
    : state_(std::make_unique<State>()) {
    const auto pixels = static_cast<std::uint64_t>(config.width) * config.height;
    if (config.width < 16 || config.height < 16 || config.width > 4096 || config.height > 4096 ||
        config.width % 2 || config.height % 2 || pixels > 4096 * 2160 || !config.framesPerSecond || config.framesPerSecond > 120 ||
        config.bitrate < 64000 || config.bitrate > 100000000) {
        throw std::invalid_argument("Invalid video configuration");
    }
    if (!softwareFactory) {
        throw std::invalid_argument("Software video backend factory required");
    }
    state_->config = config;
    state_->hardwareFactories = std::move(hardwareFactories);
    state_->softwareFactory = std::move(softwareFactory);
    state_->device = device;
    if (state_->initializeHardware()) {
        return;
    }
    state_->fallbackToSoftware();
}
VideoEncoder::~VideoEncoder() = default;
bool VideoEncoder::hardware() const { return state_->hardware(); }
bool VideoEncoder::gpu() const { return state_->gpu(); }
std::optional<VideoPixelFormat> VideoEncoder::preferredPixelFormat() const {
    return state_->active ? state_->active->preferredPixelFormat() : std::nullopt;
}
std::expected<EncodedVideoFrame, VideoEncodeError> VideoEncoder::encodeTexture(ID3D11Texture2D* bgra, std::uint64_t timestamp, bool forceKeyFrame) {
    auto& state = *state_;
    if (!state.gpu()) {
        return std::unexpected(VideoEncodeError::kGpuUnavailable);
    }
    if (timestamp > static_cast<std::uint64_t>(std::numeric_limits<long long>::max()) / 10 || (state.lastTimestamp && timestamp <= *state.lastTimestamp)) {
        return std::unexpected(VideoEncodeError::kInvalidTimestamp);
    }
    const bool keyRequired = forceKeyFrame || state.codec.empty() || state.baselinePending;
    auto encoded = state.active->encodeTexture(bgra, timestamp, keyRequired);
    if (auto result = state.acceptHardware(std::move(encoded), timestamp, keyRequired)) {
        return std::move(*result);
    }
    // Some hardware encoders emit invalid forced refreshes after rate changes.
    // A fresh transform can restore its independently decodable first frame.
    if (bgra && keyRequired && !state.codec.empty() && !state.refreshRebuilt) {
        state.refreshRebuilt = true;
        if (state.rebuildActiveHardware() && state.gpu()) {
            state.baselinePending = true;
            if (auto result = state.acceptHardware(state.active->encodeTexture(bgra, timestamp, true), timestamp, true)) {
                return std::move(*result);
            }
        }
    }
    state.fallbackToSoftware();
    return std::unexpected(VideoEncodeError::kGpuUnavailable); // Caller reads back and re-encodes this same snapshot.
}
void VideoEncoder::setRate(std::uint32_t framesPerSecond, std::uint32_t bitrate) {
    if (!framesPerSecond || framesPerSecond > 120 || bitrate < 64000 || bitrate > 100000000) {
        throw std::invalid_argument("Invalid adaptive video rate");
    }
    if (state_->config.framesPerSecond == framesPerSecond && state_->config.bitrate == bitrate) {
        return;
    }
    state_->config.framesPerSecond = framesPerSecond;
    state_->config.bitrate = bitrate;
    if (state_->hardware() && !state_->active->setRate(framesPerSecond, bitrate)) {
        state_->fallbackToSoftware();
        return;
    }
    if (state_->active && !state_->hardware()) {
        (void)state_->active->setRate(framesPerSecond, bitrate);
    }
}
std::expected<EncodedVideoFrame, VideoEncodeError> VideoEncoder::encodePreconverted(std::span<const std::uint8_t> bgra, std::size_t stride, std::span<const std::uint8_t> yuv, VideoPixelFormat format, std::uint64_t timestampMicroseconds, bool forceKeyFrame) {
    auto& state = *state_;
    const auto pixels = static_cast<std::size_t>(state.config.width) * state.config.height;
    const auto yuvBytes = pixels * 3 / 2;
    const bool directYuvOnly = bgra.empty() && (state.hardware() ? format == VideoPixelFormat::kNv12
                                                                 : (format == VideoPixelFormat::kI420 || format == VideoPixelFormat::kNv12));
    if (yuv.size() < yuvBytes ||
        (!directYuvOnly && (stride < static_cast<std::size_t>(state.config.width) * 4 || stride > 64 * 1024 * 1024 / state.config.height || bgra.size() < stride * state.config.height))) {
        return std::unexpected(VideoEncodeError::kInvalidPixels);
    }
    if (timestampMicroseconds > static_cast<std::uint64_t>(std::numeric_limits<long long>::max()) / 10 ||
        (state.lastTimestamp && timestampMicroseconds <= *state.lastTimestamp)) {
        return std::unexpected(VideoEncodeError::kInvalidTimestamp);
    }
    if (state.hardware()) {
        const auto targetFormat = state.active->preferredPixelFormat().value_or(VideoPixelFormat::kNv12);
        std::span<const std::uint8_t> hardwareYuv = yuv;
        if (format != targetFormat) {
            state.scratch.resize(yuvBytes);
            if (!convertVideoPixels(bgra, stride, state.config.width, state.config.height, targetFormat, state.scratch)) {
                return std::unexpected(VideoEncodeError::kInvalidPixels);
            }
            hardwareYuv = state.scratch;
        }
        const bool keyRequired = forceKeyFrame || state.codec.empty() || state.baselinePending;
        auto encoded = state.active->encodeYuv(hardwareYuv, targetFormat, timestampMicroseconds, keyRequired);
        if (auto result = state.acceptHardware(std::move(encoded), timestampMicroseconds, keyRequired)) {
            return std::move(*result);
        }
        state.fallbackToSoftware();
        forceKeyFrame = true;
    }
    std::expected<VideoBackendFrame, VideoEncodeError> backendResult = std::unexpected(VideoEncodeError::kInvalidPixels);
    const bool key = forceKeyFrame || state.baselinePending;
    if (format == VideoPixelFormat::kI420 || (bgra.empty() && format == VideoPixelFormat::kNv12)) {
        backendResult = state.active->encodeYuv(yuv, format, timestampMicroseconds, key);
    } else if (!bgra.empty()) {
        backendResult = state.active->encodeBgra(bgra, stride, timestampMicroseconds, key);
    }
    if (!backendResult) {
        return std::unexpected(backendResult.error());
    }
    const bool reset = state.baselinePending;
    state.baselinePending = false;
    state.codec = backendResult->codec;
    state.lastTimestamp = backendResult->timestampMicroseconds;
    return EncodedVideoFrame{std::move(backendResult->bytes), std::move(backendResult->codec), backendResult->timestampMicroseconds, backendResult->keyFrame, reset};
}
std::expected<EncodedVideoFrame, VideoEncodeError> VideoEncoder::encode(std::span<const std::uint8_t> bgra, std::size_t stride, std::uint64_t timestampMicroseconds, bool forceKeyFrame) {
    auto& state = *state_;
    if (stride < static_cast<std::size_t>(state.config.width) * 4 || stride > 64 * 1024 * 1024 / state.config.height || bgra.size() < stride * state.config.height) {
        return std::unexpected(VideoEncodeError::kInvalidPixels);
    }
    if (state.hardware()) {
        const auto targetFormat = state.active->preferredPixelFormat().value_or(VideoPixelFormat::kNv12);
        state.scratch.resize(static_cast<std::size_t>(state.config.width) * state.config.height * 3 / 2);
        if (!convertVideoPixels(bgra, stride, state.config.width, state.config.height, targetFormat, state.scratch)) {
            return std::unexpected(VideoEncodeError::kInvalidPixels);
        }
        return encodePreconverted(bgra, stride, state.scratch, targetFormat, timestampMicroseconds, forceKeyFrame);
    }
    if (timestampMicroseconds > static_cast<std::uint64_t>(std::numeric_limits<long long>::max()) / 10 ||
        (state.lastTimestamp && timestampMicroseconds <= *state.lastTimestamp)) {
        return std::unexpected(VideoEncodeError::kInvalidTimestamp);
    }
    auto backendResult = state.active->encodeBgra(bgra, stride, timestampMicroseconds, forceKeyFrame || state.baselinePending);
    if (!backendResult) {
        return std::unexpected(backendResult.error());
    }
    const bool reset = state.baselinePending;
    state.baselinePending = false;
    state.codec = backendResult->codec;
    state.lastTimestamp = backendResult->timestampMicroseconds;
    return EncodedVideoFrame{std::move(backendResult->bytes), std::move(backendResult->codec), backendResult->timestampMicroseconds, backendResult->keyFrame, reset};
}
} // namespace ultraterimal::agent
