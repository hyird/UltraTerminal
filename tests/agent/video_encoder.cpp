#include <iostream>
#include <memory>
#include <stdexcept>
#include <vector>

#include <wels/codec_api.h>

#include "features/desktop/avc.protocol.h"
#include "features/desktop/software_video.transport.h"
#include "features/desktop/video.transport.h"

namespace {
enum class Fault { kNone,
                   kUnavailable,
                   kEncode,
                   kRate,
                   kMalformed,
                   kUndecodableKey,
                   kTimestamp,
                   kFalseKey };
Fault fault = Fault::kNone;
unsigned creations = 0, destructions = 0;

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void decode(const ultraterimal::agent::EncodedVideoFrame& frame) {
    ISVCDecoder* raw = nullptr;
    require(WelsCreateDecoder(&raw) == 0 && raw, "Create decoder");
    struct Owner {
        ISVCDecoder* value;
        ~Owner() {
            value->Uninitialize();
            WelsDestroyDecoder(value);
        }
    } owner{raw};
    SDecodingParam config{};
    config.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_AVC;
    config.eEcActiveIdc = ERROR_CON_DISABLE;
    require(raw->Initialize(&config) == 0, "Initialize decoder");
    unsigned char* planes[3]{};
    SBufferInfo info{};
    require(raw->DecodeFrameNoDelay(reinterpret_cast<const unsigned char*>(frame.annexB.data()), static_cast<int>(frame.annexB.size()), planes, &info) == dsErrorFree && info.iBufferStatus == 1,
            "Fallback is not independently decodable");
    require(info.UsrData.sSystemBuffer.iWidth == 64 && info.UsrData.sSystemBuffer.iHeight == 64 && planes[0][0] > 85 && planes[0][0] < 105,
            "Fallback lost current pixels or dimensions");
}

class FakeHardwareBackend final : public ultraterimal::agent::VideoEncoderBackend {
  public:
    FakeHardwareBackend(ultraterimal::agent::VideoEncoderConfig config, bool gpuMode)
        : gpuMode_(gpuMode),
          encoder_(config),
          pixels_(static_cast<std::size_t>(config.width) * config.height * 4, 90) {}
    ~FakeHardwareBackend() override { ++destructions; }

    ultraterimal::agent::VideoBackendKind kind() const noexcept override {
        return gpuMode_ ? ultraterimal::agent::VideoBackendKind::kHardwareGpu
                        : ultraterimal::agent::VideoBackendKind::kHardwareCpu;
    }
    std::optional<ultraterimal::agent::VideoPixelFormat> preferredPixelFormat() const noexcept override {
        if (gpuMode_) {
            return std::nullopt;
        }
        return ultraterimal::agent::VideoPixelFormat::kNv12;
    }
    bool setRate(std::uint32_t, std::uint32_t) override { return fault != Fault::kRate; }
    std::expected<ultraterimal::agent::VideoBackendFrame, ultraterimal::agent::VideoEncodeError> encodeTexture(ID3D11Texture2D*, std::uint64_t timestamp, bool key) override {
        if (!gpuMode_) {
            return std::unexpected(ultraterimal::agent::VideoEncodeError::kGpuUnavailable);
        }
        return produce(timestamp, key);
    }
    std::expected<ultraterimal::agent::VideoBackendFrame, ultraterimal::agent::VideoEncodeError> encodeYuv(std::span<const std::uint8_t>, ultraterimal::agent::VideoPixelFormat, std::uint64_t timestamp, bool key) override {
        return produce(timestamp, key);
    }
    std::expected<ultraterimal::agent::VideoBackendFrame, ultraterimal::agent::VideoEncodeError> encodeBgra(std::span<const std::uint8_t>, std::size_t, std::uint64_t timestamp, bool key) override {
        return produce(timestamp, key);
    }

  private:
    std::expected<ultraterimal::agent::VideoBackendFrame, ultraterimal::agent::VideoEncodeError> produce(std::uint64_t timestamp, bool key) {
        if (fault == Fault::kEncode) {
            return std::unexpected(ultraterimal::agent::VideoEncodeError::kCodecFailure);
        }
        auto frame = encoder_.encode(pixels_, 64 * 4, timestamp, key);
        require(bool(frame), "Fake hardware encode");
        if (fault == Fault::kMalformed) {
            frame->annexB.assign({0, 0, 1, 7});
        }
        if (fault == Fault::kUndecodableKey) {
            for (std::size_t at = 2; at + 2 < frame->annexB.size(); ++at) {
                if (frame->annexB[at - 2] == 0 && frame->annexB[at - 1] == 0 && frame->annexB[at] == 1 && (frame->annexB[at + 1] & 31) == 5) {
                    frame->annexB.resize(at + 3);
                    frame->annexB.back() = '\xff';
                    break;
                }
            }
            require(bool(ultraterimal::agent::describeAvcFrame(
                        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(frame->annexB.data()), frame->annexB.size()),
                        frame->codec)),
                    "Undecodable refresh must pass structural validation");
        }
        return ultraterimal::agent::VideoBackendFrame{
            std::move(frame->annexB),
            {},
            fault == Fault::kTimestamp ? timestamp + 1 : timestamp,
            fault == Fault::kFalseKey ? !frame->keyFrame : frame->keyFrame};
    }

    bool gpuMode_;
    ultraterimal::agent::SoftwareVideoEncoder encoder_;
    std::vector<std::uint8_t> pixels_;
};

std::unique_ptr<ultraterimal::agent::VideoEncoderBackend> makeFakeHardware(const ultraterimal::agent::VideoEncoderConfig& config, ID3D11Device*) {
    ++creations;
    if (fault == Fault::kUnavailable) {
        throw std::runtime_error("Optional media unavailable");
    }
    return std::make_unique<FakeHardwareBackend>(config, false);
}

void testGpuRefreshRebuildAndFallback() {
    using namespace ultraterimal::agent;
    unsigned gpuCreations = 0;
    unsigned gpuDestructions = 0;
    bool failInitialEncode = false;
    bool failAllEncodes = false;

    class GpuCountingBackend final : public VideoEncoderBackend {
      public:
        GpuCountingBackend(VideoEncoderConfig config, unsigned& destructionCount, bool& failOnce, bool& failAlways)
            : inner_(config, true), destructions_(destructionCount), failOnce_(failOnce), failAlways_(failAlways) {}
        ~GpuCountingBackend() override { ++destructions_; }
        VideoBackendKind kind() const noexcept override { return inner_.kind(); }
        std::optional<VideoPixelFormat> preferredPixelFormat() const noexcept override { return inner_.preferredPixelFormat(); }
        bool setRate(std::uint32_t fps, std::uint32_t bitrate) override { return inner_.setRate(fps, bitrate); }
        std::expected<VideoBackendFrame, VideoEncodeError> encodeTexture(ID3D11Texture2D* tex, std::uint64_t ts, bool key) override {
            if (failAlways_) {
                return std::unexpected(VideoEncodeError::kGpuUnavailable);
            }
            if (failOnce_) {
                failOnce_ = false;
                return std::unexpected(VideoEncodeError::kGpuUnavailable);
            }
            return inner_.encodeTexture(tex, ts, key);
        }
        std::expected<VideoBackendFrame, VideoEncodeError> encodeYuv(std::span<const std::uint8_t> yuv, VideoPixelFormat fmt, std::uint64_t ts, bool key) override {
            return inner_.encodeYuv(yuv, fmt, ts, key);
        }
        std::expected<VideoBackendFrame, VideoEncodeError> encodeBgra(std::span<const std::uint8_t> bgra, std::size_t stride, std::uint64_t ts, bool key) override {
            return inner_.encodeBgra(bgra, stride, ts, key);
        }

      private:
        FakeHardwareBackend inner_;
        unsigned& destructions_;
        bool& failOnce_;
        bool& failAlways_;
    };

    auto gpuFactory = [&](const VideoEncoderConfig& config, ID3D11Device*) -> std::unique_ptr<VideoEncoderBackend> {
        ++gpuCreations;
        return std::make_unique<GpuCountingBackend>(config, gpuDestructions, failInitialEncode, failAllEncodes);
    };
    int dummyTextureStorage = 0;
    auto* fakeTexture = reinterpret_cast<ID3D11Texture2D*>(&dummyTextureStorage);
    VideoEncoder encoder({64, 64, 1000000, 60}, {gpuFactory}, defaultSoftwareVideoBackendFactory());
    require(encoder.gpu() && encoder.hardware(), "GPU backend must be active");

    auto first = encoder.encodeTexture(fakeTexture, 1, true);
    require(first && first->keyFrame && !first->baselineReset, "GPU baseline invalid");

    // First keyframe failure triggers one rebuild (refreshRebuilt) and recovers cleanly.
    failInitialEncode = true;
    auto recovered = encoder.encodeTexture(fakeTexture, 2, true);
    require(recovered && recovered->keyFrame && recovered->baselineReset && encoder.gpu(), "GPU refresh rebuild did not recover");
    require(gpuCreations == 2 && gpuDestructions == 1, "Expected single GPU rebuild");

    // Second failure must not rebuild again and must fall back to software.
    failAllEncodes = true;
    auto failed = encoder.encodeTexture(fakeTexture, 3, true);
    require(!failed && failed.error() == VideoEncodeError::kGpuUnavailable && !encoder.gpu() && !encoder.hardware(),
            "Repeated GPU failure did not fall back to software");
    require(gpuCreations == 2 && gpuDestructions == 2, "GPU backend should not rebuild twice");

    std::vector<std::uint8_t> pixels(64 * 64 * 4, 90);
    auto sw = encoder.encode(pixels, 64 * 4, 3, true);
    require(sw && sw->keyFrame && sw->baselineReset, "Software fallback after GPU failure invalid");
    decode(*sw);
}
} // namespace

int main() {
    using namespace ultraterimal::agent;
    try {
        std::vector<std::uint8_t> pixels(64 * 64 * 4, 90);
        for (auto failure : {Fault::kUnavailable, Fault::kEncode, Fault::kRate, Fault::kMalformed, Fault::kUndecodableKey, Fault::kTimestamp, Fault::kFalseKey}) {
            fault = failure == Fault::kUnavailable ? failure : Fault::kNone;
            const auto before = creations;
            VideoEncoder encoder({64, 64, 1000000, 60}, {makeFakeHardware}, defaultSoftwareVideoBackendFactory());
            auto first = encoder.encode(pixels, 256, 1, true);
            require(first && first->keyFrame && !first->baselineReset, "Initial baseline invalid");
            decode(*first);
            require(!encoder.encode({}, 256, 2) && !encoder.encode(pixels, 256, 1), "Invalid input accepted");
            fault = failure;
            if (failure != Fault::kUndecodableKey) {
                encoder.setRate(30, 2000000);
            }
            auto fallback = encoder.encode(pixels, 256, 2, true);
            require(fallback && fallback->keyFrame && fallback->timestampMicroseconds == 2 && !encoder.hardware(), "Hardware failure did not fall back");
            require(fallback->baselineReset == (failure != Fault::kUnavailable), "Failover did not announce exactly one new baseline");
            decode(*fallback);
            fault = Fault::kNone;
            for (std::uint64_t timestamp = 3; timestamp < 20; ++timestamp) {
                const auto next = encoder.encode(pixels, 256, timestamp);
                if (!next) {
                    std::cerr << "Fallback encode error=" << static_cast<int>(next.error()) << " timestamp=" << timestamp << '\n';
                }
                require(next && !next->baselineReset && !encoder.hardware(), "Failed hardware retried or baseline repeatedly reset");
            }
            require(creations == before + 1, "Unbounded hardware retry");
        }
        require(destructions == 6, "Hardware codec was not released on failure");
        fault = Fault::kNone;
        const std::vector<std::vector<std::uint8_t>> malformed{{}, {0, 0, 1}, {0, 0, 1, 0x87, 66, 0, 30}, {0, 0, 1, 0x65, 1}, {0, 0, 1, 0x67, 66}, {0, 0, 1, 0x67, 66, 0, 30, 0, 0, 1, 0x68, 1}};
        for (const auto& bytes : malformed) {
            require(!describeAvcFrame(bytes, "avc1.42001E"), "Malformed or incomplete AVC accepted");
        }
        testGpuRefreshRebuildAndFallback();
        std::cout << "PASS: hardware absence, timeout, rate failures, malformed output, timestamp/key mismatch, baseline reset, GPU rebuild, decoding and bounded retries\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
