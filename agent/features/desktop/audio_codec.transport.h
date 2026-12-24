#pragma once

#include <span>
#include <string>
#include <tl/expected.hpp>

struct OpusEncoder;

namespace ultraterimal::agent {

// RAII Opus encoder for 48 kHz stereo 20 ms float32 frames.
class AudioOpusEncoder {
  public:
    AudioOpusEncoder();
    ~AudioOpusEncoder();
    AudioOpusEncoder(const AudioOpusEncoder&) = delete;
    AudioOpusEncoder& operator=(const AudioOpusEncoder&) = delete;
    AudioOpusEncoder(AudioOpusEncoder&& other) noexcept;
    AudioOpusEncoder& operator=(AudioOpusEncoder&& other) noexcept;

    tl::expected<std::string, int> encode(std::span<const float> stereoSamples);
    void reset() noexcept;

  private:
    OpusEncoder* encoder_ = nullptr;
};

} // namespace ultraterimal::agent
