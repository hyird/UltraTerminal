#include "video.transport.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <optional>
#include <stdexcept>

#include "avc.protocol.h"
#include "platform/windows/media_encoder.transport.h"
#include "software_video.transport.h"
#include "video_color.protocol.h"

namespace ultraterimal::agent {
struct VideoEncoder::State {
    VideoEncoderConfig config;
    std::unique_ptr<MediaEncoder> media;
    std::unique_ptr<SoftwareVideoEncoder> software;
    std::vector<std::uint8_t> nv12;
    std::optional<std::uint64_t> lastTimestamp;
    std::string codec;
    bool baselinePending = false;
    bool hardwareValidated = false;
    bool refreshRebuilt = false;
    ID3D11Device* device = nullptr; // Capture owns it until this encoder is destroyed.

    bool initialize(bool preferGpu) {
        media.reset();
        hardwareValidated = false;
        const MediaEncoderConfig settings{config.width, config.height, config.bitrate, config.framesPerSecond};
        if (device && preferGpu) {
            try {
                media = std::make_unique<MediaEncoder>(settings, device);
            } catch (const std::runtime_error&) {
            }
        }
        if (!media) {
            try {
                media = std::make_unique<MediaEncoder>(settings);
            } catch (const std::runtime_error&) {
                return false;
            }
        }
        return true;
    }

    void fallback() {
        media.reset();
        hardwareValidated = false;
        software = std::make_unique<SoftwareVideoEncoder>(config);
        baselinePending = !codec.empty();
    }
    std::optional<EncodedVideoFrame> acceptHardware(std::expected<MediaEncodedFrame, HRESULT> result, std::uint64_t timestamp, bool keyRequired) {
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
VideoEncoder::VideoEncoder(VideoEncoderConfig config, ID3D11Device* device) : state_(std::make_unique<State>()) {
    const auto pixels = static_cast<std::uint64_t>(config.width) * config.height;
    if (config.width < 16 || config.height < 16 || config.width > 4096 || config.height > 4096 ||
        config.width % 2 || config.height % 2 || pixels > 4096 * 2160 || !config.framesPerSecond || config.framesPerSecond > 120 ||
        config.bitrate < 64000 || config.bitrate > 100000000) {
        throw std::invalid_argument("Invalid video configuration");
    }
    state_->config = config;
    state_->device = device;
    if (state_->initialize(true)) {
        return;
    }
    state_->fallback();
}
VideoEncoder::~VideoEncoder() = default;
bool VideoEncoder::hardware() const { return state_->media != nullptr; }
bool VideoEncoder::gpu() const { return state_->media && state_->media->gpu(); }
std::optional<VideoPixelFormat> VideoEncoder::preferredPixelFormat() const {
    if (gpu()) {
        return std::nullopt;
    }
    return state_->media ? VideoPixelFormat::kNv12 : VideoPixelFormat::kI420;
}
std::expected<EncodedVideoFrame, VideoEncodeError> VideoEncoder::encodeTexture(ID3D11Texture2D* bgra, std::uint64_t timestamp, bool forceKeyFrame) {
    auto& state = *state_;
    if (!gpu()) {
        return std::unexpected(VideoEncodeError::kGpuUnavailable);
    }
    if (timestamp > static_cast<std::uint64_t>(std::numeric_limits<long long>::max()) / 10 || (state.lastTimestamp && timestamp <= *state.lastTimestamp)) {
        return std::unexpected(VideoEncodeError::kInvalidTimestamp);
    }
    const bool keyRequired = forceKeyFrame || state.codec.empty() || state.baselinePending;
    auto encoded = state.media->encodeTexture(bgra, timestamp, keyRequired);
    if (auto result = state.acceptHardware(std::move(encoded), timestamp, keyRequired)) {
        return std::move(*result);
    }
    // Some hardware encoders emit invalid forced refreshes after rate changes.
    // A fresh transform can restore its independently decodable first frame.
    if (bgra && keyRequired && !state.codec.empty() && !state.refreshRebuilt) {
        state.refreshRebuilt = true;
        if (state.initialize(true) && state.media->gpu()) {
            state.baselinePending = true;
            if (auto result = state.acceptHardware(state.media->encodeTexture(bgra, timestamp, true), timestamp, true)) {
                return std::move(*result);
            }
        }
    }
    state.fallback();
    return std::unexpected(VideoEncodeError::kGpuUnavailable); // Caller reads back and re-encodes this same snapshot.
}
void VideoEncoder::setRate(std::uint32_t framesPerSecond, std::uint32_t bitrate) {
    if (!framesPerSecond || framesPerSecond > 120 || bitrate < 64000 || bitrate > 100000000) {
        throw std::invalid_argument("Invalid adaptive video rate");
    }
    state_->config.framesPerSecond = framesPerSecond;
    state_->config.bitrate = bitrate;
    if (state_->media && !state_->media->setRate(framesPerSecond, bitrate)) {
        state_->fallback();
    }
    if (state_->software) {
        state_->software->setRate(framesPerSecond, bitrate);
    }
}
std::expected<EncodedVideoFrame, VideoEncodeError> VideoEncoder::encodePreconverted(std::span<const std::uint8_t> bgra, std::size_t stride, std::span<const std::uint8_t> yuv, VideoPixelFormat format, std::uint64_t timestampMicroseconds, bool forceKeyFrame) {
    auto& state = *state_;
    const auto pixels = static_cast<std::size_t>(state.config.width) * state.config.height;
    const auto yuvBytes = pixels * 3 / 2;
    const bool directYuvOnly = bgra.empty() && ((state.media && format == VideoPixelFormat::kNv12) || (!state.media && format == VideoPixelFormat::kI420));
    if (yuv.size() < yuvBytes ||
        (!directYuvOnly && (stride < static_cast<std::size_t>(state.config.width) * 4 || stride > 64 * 1024 * 1024 / state.config.height || bgra.size() < stride * state.config.height))) {
        return std::unexpected(VideoEncodeError::kInvalidPixels);
    }
    if (timestampMicroseconds > static_cast<std::uint64_t>(std::numeric_limits<long long>::max()) / 10 ||
        (state.lastTimestamp && timestampMicroseconds <= *state.lastTimestamp)) {
        return std::unexpected(VideoEncodeError::kInvalidTimestamp);
    }
    if (state.media) {
        std::span<const std::uint8_t> nv12Input = yuv;
        if (format != VideoPixelFormat::kNv12) {
            state.nv12.resize(yuvBytes);
            if (!convertVideoPixels(bgra, stride, state.config.width, state.config.height, VideoPixelFormat::kNv12, state.nv12)) {
                return std::unexpected(VideoEncodeError::kInvalidPixels);
            }
            nv12Input = state.nv12;
        }
        const bool keyRequired = forceKeyFrame || state.codec.empty() || state.baselinePending;
        auto encoded = state.media->encode(nv12Input, timestampMicroseconds, keyRequired);
        if (auto result = state.acceptHardware(std::move(encoded), timestampMicroseconds, keyRequired)) {
            return std::move(*result);
        }
        if (!state.software) {
            state.fallback();
        }
        forceKeyFrame = true;
    }
    std::expected<EncodedVideoFrame, VideoEncodeError> result = std::unexpected(VideoEncodeError::kInvalidPixels);
    if (!state.media && format == VideoPixelFormat::kI420) {
        result = state.software->encodeI420(yuv, timestampMicroseconds, forceKeyFrame || state.baselinePending);
    } else if (!state.media && bgra.empty() && format == VideoPixelFormat::kNv12) {
        std::vector<std::uint8_t> i420(yuvBytes);
        std::memcpy(i420.data(), yuv.data(), pixels);
        const auto chromaCount = pixels / 4;
        const auto* uv = yuv.data() + pixels;
        auto* u = i420.data() + pixels;
        auto* v = u + chromaCount;
        for (std::size_t i = 0; i < chromaCount; ++i) {
            u[i] = uv[i * 2];
            v[i] = uv[i * 2 + 1];
        }
        result = state.software->encodeI420(i420, timestampMicroseconds, forceKeyFrame || state.baselinePending);
    } else if (!bgra.empty()) {
        result = state.software->encode(bgra, stride, timestampMicroseconds, forceKeyFrame || state.baselinePending);
    }
    if (result) {
        result->baselineReset = state.baselinePending;
        state.baselinePending = false;
        state.codec = result->codec;
        state.lastTimestamp = timestampMicroseconds;
    }
    if (!state.media && !state.nv12.empty()) {
        std::vector<std::uint8_t>().swap(state.nv12);
    }
    return result;
}
std::expected<EncodedVideoFrame, VideoEncodeError> VideoEncoder::encode(std::span<const std::uint8_t> bgra, std::size_t stride, std::uint64_t timestampMicroseconds, bool forceKeyFrame) {
    auto& state = *state_;
    if (stride < static_cast<std::size_t>(state.config.width) * 4 || stride > 64 * 1024 * 1024 / state.config.height || bgra.size() < stride * state.config.height) {
        return std::unexpected(VideoEncodeError::kInvalidPixels);
    }
    if (state.media) {
        state.nv12.resize(static_cast<std::size_t>(state.config.width) * state.config.height * 3 / 2);
        if (!convertVideoPixels(bgra, stride, state.config.width, state.config.height, VideoPixelFormat::kNv12, state.nv12)) {
            return std::unexpected(VideoEncodeError::kInvalidPixels);
        }
        return encodePreconverted(bgra, stride, state.nv12, VideoPixelFormat::kNv12, timestampMicroseconds, forceKeyFrame);
    }
    if (timestampMicroseconds > static_cast<std::uint64_t>(std::numeric_limits<long long>::max()) / 10 ||
        (state.lastTimestamp && timestampMicroseconds <= *state.lastTimestamp)) {
        return std::unexpected(VideoEncodeError::kInvalidTimestamp);
    }
    auto result = state.software->encode(bgra, stride, timestampMicroseconds, forceKeyFrame || state.baselinePending);
    if (result) {
        result->baselineReset = state.baselinePending;
        state.baselinePending = false;
        state.codec = result->codec;
        state.lastTimestamp = timestampMicroseconds;
    }
    if (!state.media && !state.nv12.empty()) {
        std::vector<std::uint8_t>().swap(state.nv12);
    }
    return result;
}
} // namespace ultraterimal::agent
