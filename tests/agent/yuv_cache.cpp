#include <algorithm>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <vector>

#include "features/desktop/yuv_cache.protocol.h"

namespace {
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void fillBgra(std::vector<std::uint8_t>& bgra, std::uint32_t width, std::uint32_t height, std::uint8_t value) {
    bgra.assign(static_cast<std::size_t>(width) * height * 4, value);
}
} // namespace

int main() {
    using namespace ultraterimal::agent;
    try {
        constexpr std::uint32_t kWidth = 16;
        constexpr std::uint32_t kHeight = 16;
        constexpr std::size_t kStride = kWidth * 4;
        std::vector<std::uint8_t> bgra;
        fillBgra(bgra, kWidth, kHeight, 40);

        YuvFrameCache cache;
        // 1. First conversion uses full height.
        const auto initialRange = cache.planConversionRange(0, 1, 1, kWidth, kHeight, VideoPixelFormat::kI420, 4, 8, true);
        require(initialRange.begin == 0 && initialRange.end == kHeight, "Initial conversion must span full frame");
        require(cache.convertDirect(0, bgra, kStride, kWidth, kHeight, 0, kHeight, 1, 1, false, VideoPixelFormat::kI420),
                "Initial convertDirect failed");
        require(cache.matchesFrame(0, 1, 1, kWidth, kHeight, VideoPixelFormat::kI420), "Slot 0 must match frame 1");

        // 2. Same serial returns empty range.
        const auto sameRange = cache.planConversionRange(0, 1, 1, kWidth, kHeight, VideoPixelFormat::kI420, 2, 6, true);
        require(sameRange.empty() && sameRange.height() == 0, "Same serial must plan empty range");

        // 3. Single-slot serial + 1 aligns odd bounds and preserves outside rows.
        const auto& slot0 = cache.slot(0);
        const std::uint8_t baselineY = slot0.bytes[0];
        fillBgra(bgra, kWidth, kHeight, 200);
        const auto alignedRange = cache.planConversionRange(0, 1, 2, kWidth, kHeight, VideoPixelFormat::kI420, 3, 7, true);
        require(alignedRange.begin == 2 && alignedRange.end == 8, "Odd dirty band [3, 7) must align to [2, 8)");
        require(cache.convertDirect(0, bgra, kStride, kWidth, kHeight, 3, 7, 1, 2, true, VideoPixelFormat::kI420),
                "Incremental convertDirect failed");
        require(slot0.bytes[0] == baselineY, "Row 0 outside dirty band must be preserved");
        require(slot0.bytes[2 * kWidth] > baselineY + 50, "Row 2 inside dirty band must be updated");
        require(slot0.bytes[8 * kWidth] == baselineY, "Row 8 outside dirty band must be preserved");

        // 4. Dual-slot alternating: slot 0 at serial 1, slot 1 at serial 2 [4,8), slot 0 at serial 3 [10,14) -> union [4,14).
        YuvFrameCache dual;
        fillBgra(bgra, kWidth, kHeight, 50);
        require(dual.convertDirect(0, bgra, kStride, kWidth, kHeight, 0, kHeight, 7, 1, false, VideoPixelFormat::kNv12),
                "Dual slot 0 serial 1 failed");
        require(dual.convertDirect(1, bgra, kStride, kWidth, kHeight, 0, kHeight, 7, 1, false, VideoPixelFormat::kNv12),
                "Dual slot 1 serial 1 failed");
        require(dual.convertDirect(1, bgra, kStride, kWidth, kHeight, 4, 8, 7, 2, true, VideoPixelFormat::kNv12),
                "Dual slot 1 serial 2 failed");
        const auto unionRange = dual.planConversionRange(0, 7, 3, kWidth, kHeight, VideoPixelFormat::kNv12, 10, 14, true);
        require(unionRange.begin == 4 && unionRange.end == 14, "Cross-slot serial + 2 must plan union [4, 14)");

        // 4b. Direct-converted frame returning empty planConversionRange must keep its true dirty band
        // so the alternate slot computes the full cross-slot union rather than [0, 0).
        const auto noopRange = dual.planConversionRange(1, 7, 2, kWidth, kHeight, VideoPixelFormat::kNv12, 4, 8, true);
        require(noopRange.empty(), "Already direct-converted slot 1 must plan empty range");
        require(dual.slot(1).hasDirtyBand && dual.slot(1).dirtyRowBegin == 4 && dual.slot(1).dirtyRowEnd == 8,
                "Direct-converted slot 1 must retain its dirty band [4, 8)");
        const auto preservedUnion = dual.planConversionRange(0, 7, 3, kWidth, kHeight, VideoPixelFormat::kNv12, 10, 14, true);
        require(preservedUnion.begin == 4 && preservedUnion.end == 14,
                "Alternate slot must observe preserved dirty band from direct-converted slot");

        // 5. Epoch, geometry, format mismatch or skipped serial falls back to full frame.
        require(dual.planConversionRange(0, 8, 2, kWidth, kHeight, VideoPixelFormat::kNv12, 4, 8, true).height() == kHeight,
                "Epoch change must trigger full frame");
        require(dual.planConversionRange(0, 7, 2, kWidth + 2, kHeight, VideoPixelFormat::kNv12, 4, 8, true).height() == kHeight,
                "Width change must trigger full frame");
        require(dual.planConversionRange(0, 7, 2, kWidth, kHeight, VideoPixelFormat::kI420, 4, 8, true).height() == kHeight,
                "Format change must trigger full frame");
        require(dual.planConversionRange(0, 7, 10, kWidth, kHeight, VideoPixelFormat::kNv12, 4, 8, true).height() == kHeight,
                "Skipped serial must trigger full frame");

        // 6. clearMetadata resets cache to full frame.
        dual.setActiveSlot(1);
        require(dual.activeSlot() == 1, "Active slot setter failed");
        dual.clearMetadata();
        require(dual.activeSlot() == 0, "clearMetadata must reset active slot");
        require(!dual.matchesFrame(0, 7, 1, kWidth, kHeight, VideoPixelFormat::kNv12), "clearMetadata must invalidate slot 0");
        require(dual.planConversionRange(0, 7, 1, kWidth, kHeight, VideoPixelFormat::kNv12, 4, 8, true).height() == kHeight,
                "clearMetadata must force full frame");

        std::cout << "PASS: YuvFrameCache full/noop/aligned/cross-slot/invalidation planning and conversion\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
