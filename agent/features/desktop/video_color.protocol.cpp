#include "video_color.protocol.h"

#include <cstring>
#include <emmintrin.h>
#include <intrin.h>

#include "video_color_avx2.protocol.h"

namespace ultraterimal::agent {
namespace {
// Sum the two channel pairs of each BGRA pixel into adjacent 32-bit lanes.
__m128i matrixPair(__m128i pixels, __m128i coefficients) {
    const auto products = _mm_madd_epi16(pixels, coefficients);
    const auto sums = _mm_add_epi32(products, _mm_shuffle_epi32(products, _MM_SHUFFLE(2, 3, 0, 1)));
    return _mm_shuffle_epi32(sums, _MM_SHUFFLE(2, 0, 2, 0));
}
__m128i roundedChroma(__m128i top, __m128i bottom, bool high) {
    const auto zero = _mm_setzero_si128();
    const auto rows = high ? _mm_add_epi16(_mm_unpackhi_epi8(top, zero), _mm_unpackhi_epi8(bottom, zero))
                           : _mm_add_epi16(_mm_unpacklo_epi8(top, zero), _mm_unpacklo_epi8(bottom, zero));
    return _mm_srli_epi16(_mm_add_epi16(_mm_add_epi16(rows, _mm_srli_si128(rows, 8)), _mm_set1_epi16(2)), 2);
}
__m128i chromaBytes(__m128i pixels, __m128i coefficients) {
    const auto values = _mm_add_epi32(_mm_srai_epi32(_mm_add_epi32(matrixPair(pixels, coefficients), _mm_set1_epi32(128)), 8), _mm_set1_epi32(128));
    return _mm_packus_epi16(_mm_packs_epi32(values, _mm_setzero_si128()), _mm_setzero_si128());
}
} // namespace
bool videoPixelAvx2Available() {
    static const bool available = [] {
        int registers[4]{};
        __cpuid(registers, 0);
        if (registers[0] < 7) {
            return false;
        }
        __cpuidex(registers, 1, 0);
        constexpr int required = (1 << 26) | (1 << 27) | (1 << 28); // XSAVE, OSXSAVE, AVX.
        if ((registers[2] & required) != required || (_xgetbv(0) & 6) != 6) {
            return false;
        }
        __cpuidex(registers, 7, 0);
        return (registers[1] & (1 << 5)) != 0;
    }();
    return available;
}
// BT.601 limited-range matrix; codec adapters own color signaling.
bool convertVideoPixelRows(std::span<const std::uint8_t> bgra, std::size_t stride,
                           std::uint32_t width, std::uint32_t height,
                           std::uint32_t rowBegin, std::uint32_t rowEnd,
                           VideoPixelFormat format, std::span<std::uint8_t> output, VideoPixelBackend backend) {
    if (!width || !height || width % 2 || height % 2 || width > 4096 || height > 4096 ||
        rowBegin > rowEnd || rowEnd > height || rowBegin % 2 || rowEnd % 2 ||
        static_cast<std::uint64_t>(width) * height > 4096 * 2160 ||
        stride < static_cast<std::size_t>(width) * 4 || stride > 64 * 1024 * 1024 / height ||
        bgra.size() < stride * height || output.size() < static_cast<std::size_t>(width) * height * 3 / 2 ||
        (format != VideoPixelFormat::kI420 && format != VideoPixelFormat::kNv12) ||
        (backend != VideoPixelBackend::kAutomatic && backend != VideoPixelBackend::kSse2 && backend != VideoPixelBackend::kAvx2)) {
        return false;
    }
    if (backend != VideoPixelBackend::kSse2) {
        if (videoPixelAvx2Available()) {
            if (rowBegin < rowEnd) {
                detail::convertVideoPixelRowsAvx2(bgra.data(), stride, width, height, rowBegin, rowEnd, format, output.data());
            }
            return true;
        }
        if (backend == VideoPixelBackend::kAvx2) {
            return false;
        }
    }
    if (rowBegin == rowEnd) {
        return true;
    }
    const auto pixels = static_cast<std::size_t>(width) * height;
    auto* yPlane = output.data();
    auto* uPlane = yPlane + pixels;
    const auto runRows = [&]<bool IsI420>() noexcept {
        auto* vPlane = uPlane + (IsI420 ? pixels / 4 : 1);
        constexpr std::size_t kChromaStep = IsI420 ? 1 : 2;
        const auto zero = _mm_setzero_si128();
        const auto yCoeff = _mm_setr_epi16(25, 129, 66, 0, 25, 129, 66, 0);
        const auto uCoeff = _mm_setr_epi16(112, -74, -38, 0, 112, -74, -38, 0);
        const auto vCoeff = _mm_setr_epi16(-18, -94, 112, 0, -18, -94, 112, 0);
        const auto round128 = _mm_set1_epi32(128);
        const auto bias16 = _mm_set1_epi32(16);
        const auto luma4 = [&](__m128i pixels4) noexcept -> std::uint32_t {
            const auto first = matrixPair(_mm_unpacklo_epi8(pixels4, zero), yCoeff);
            const auto second = matrixPair(_mm_unpackhi_epi8(pixels4, zero), yCoeff);
            const auto values = _mm_add_epi32(_mm_srli_epi32(_mm_add_epi32(_mm_unpacklo_epi64(first, second), round128), 8), bias16);
            return static_cast<std::uint32_t>(_mm_cvtsi128_si32(_mm_packus_epi16(_mm_packs_epi32(values, zero), zero)));
        };
        for (std::size_t y = rowBegin; y < rowEnd; y += 2) {
            const auto* first = bgra.data() + y * stride;
            const auto* second = first + stride;
            auto* lumaTop = yPlane + y * width;
            auto* lumaBot = lumaTop + width;
            const auto chromaRowBase = (y / 2) * (width / 2);
            std::size_t x = 0;
            for (; x + 4 <= width; x += 4) {
                const auto top4 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(first + x * 4));
                const auto bot4 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(second + x * 4));
                const auto packedTop = luma4(top4);
                const auto packedBot = luma4(bot4);
                std::memcpy(lumaTop + x, &packedTop, sizeof(packedTop));
                std::memcpy(lumaBot + x, &packedBot, sizeof(packedBot));
                const auto averaged = _mm_unpacklo_epi64(roundedChroma(top4, bot4, false), roundedChroma(top4, bot4, true));
                const auto u = chromaBytes(averaged, uCoeff);
                const auto v = chromaBytes(averaged, vCoeff);
                const auto index = (chromaRowBase + x / 2) * kChromaStep;
                if constexpr (IsI420) {
                    const auto packedU = static_cast<std::uint16_t>(_mm_cvtsi128_si32(u));
                    const auto packedV = static_cast<std::uint16_t>(_mm_cvtsi128_si32(v));
                    std::memcpy(uPlane + index, &packedU, sizeof(packedU));
                    std::memcpy(vPlane + index, &packedV, sizeof(packedV));
                } else {
                    const auto packed = static_cast<std::uint32_t>(_mm_cvtsi128_si32(_mm_unpacklo_epi8(u, v)));
                    std::memcpy(uPlane + index, &packed, sizeof(packed));
                }
            }
            for (; x < width; x += 2) {
                const auto* top = first + x * 4;
                const auto* bottom = second + x * 4;
                // Byte inputs give Y in [16,235] and U/V in [16,240]. No
                // saturation is needed, including after rounded chroma averaging.
                lumaTop[x] = static_cast<std::uint8_t>(((66 * top[2] + 129 * top[1] + 25 * top[0] + 128) >> 8) + 16);
                lumaTop[x + 1] = static_cast<std::uint8_t>(((66 * top[6] + 129 * top[5] + 25 * top[4] + 128) >> 8) + 16);
                lumaBot[x] = static_cast<std::uint8_t>(((66 * bottom[2] + 129 * bottom[1] + 25 * bottom[0] + 128) >> 8) + 16);
                lumaBot[x + 1] = static_cast<std::uint8_t>(((66 * bottom[6] + 129 * bottom[5] + 25 * bottom[4] + 128) >> 8) + 16);
                const int red = (top[2] + top[6] + bottom[2] + bottom[6] + 2) / 4;
                const int green = (top[1] + top[5] + bottom[1] + bottom[5] + 2) / 4;
                const int blue = (top[0] + top[4] + bottom[0] + bottom[4] + 2) / 4;
                const auto index = (chromaRowBase + x / 2) * kChromaStep;
                uPlane[index] = static_cast<std::uint8_t>(((-38 * red - 74 * green + 112 * blue + 128) >> 8) + 128);
                vPlane[index] = static_cast<std::uint8_t>(((112 * red - 94 * green - 18 * blue + 128) >> 8) + 128);
            }
        }
    };
    if (format == VideoPixelFormat::kI420) {
        runRows.template operator()<true>();
    } else {
        runRows.template operator()<false>();
    }
    return true;
}
bool convertVideoPixels(std::span<const std::uint8_t> bgra, std::size_t stride,
                        std::uint32_t width, std::uint32_t height, VideoPixelFormat format, std::span<std::uint8_t> output, VideoPixelBackend backend) {
    return convertVideoPixelRows(bgra, stride, width, height, 0, height, format, output, backend);
}
} // namespace ultraterimal::agent
