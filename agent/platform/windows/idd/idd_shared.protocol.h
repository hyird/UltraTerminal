#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>

namespace ultraterimal::agent::idd {

inline constexpr wchar_t kShmName[] = L"Global\\UltraterimalIddFrameShm";
inline constexpr wchar_t kEventName[] = L"Global\\UltraterimalIddFrameEvent";
inline constexpr wchar_t kHardwareId[] = L"Root\\UltraterimalIdd";
inline constexpr wchar_t kAdapterFriendlyName[] = L"Ultraterimal Virtual Display";

inline constexpr std::uint32_t kShmMagic = 0x55544944u; // "UTID"
inline constexpr std::uint32_t kShmVersion = 3u;
inline constexpr std::uint32_t kSlotCount = 3u;
inline constexpr std::uint32_t kMinCustomWidth = 640u;
inline constexpr std::uint32_t kMinCustomHeight = 480u;
inline constexpr std::uint32_t kMaxWidth = 3840u;
inline constexpr std::uint32_t kMaxHeight = 2160u;
inline constexpr std::size_t kMaxFrameBytes = static_cast<std::size_t>(kMaxWidth) * kMaxHeight * 4u;
inline constexpr std::uint32_t kFormatBgra8 = 87u; // DXGI_FORMAT_B8G8R8A8_UNORM

inline constexpr bool isValidCustomMode(std::uint32_t width, std::uint32_t height) noexcept {
    return width >= kMinCustomWidth && width <= kMaxWidth &&
           height >= kMinCustomHeight && height <= kMaxHeight &&
           (width % 2u) == 0u && (height % 2u) == 0u;
}

struct DirtyRect {
    std::int32_t left = 0;
    std::int32_t top = 0;
    std::int32_t right = 0;
    std::int32_t bottom = 0;
};

struct DirtyBand {
    std::uint32_t rowBegin = 0;
    std::uint32_t rowEnd = 0;
    std::uint64_t changedPixels = 0;
    bool fullFrame = true;
};

inline DirtyBand computeDirtyBand(std::uint32_t width, std::uint32_t height, std::span<const DirtyRect> rects) noexcept {
    const std::uint64_t totalPixels = static_cast<std::uint64_t>(width) * height;
    if (!width || !height || rects.empty() || rects.size() > 64u) {
        return {0u, height, totalPixels, true};
    }
    std::uint32_t minTop = height;
    std::uint32_t maxBottom = 0;
    std::uint64_t area = 0;
    for (const auto& rect : rects) {
        const auto l = static_cast<std::uint32_t>(std::clamp<std::int64_t>(rect.left, 0, width));
        const auto t = static_cast<std::uint32_t>(std::clamp<std::int64_t>(rect.top, 0, height));
        const auto r = static_cast<std::uint32_t>(std::clamp<std::int64_t>(rect.right, 0, width));
        const auto b = static_cast<std::uint32_t>(std::clamp<std::int64_t>(rect.bottom, 0, height));
        if (l < r && t < b) {
            minTop = std::min(minTop, t);
            maxBottom = std::max(maxBottom, b);
            area += static_cast<std::uint64_t>(r - l) * (b - t);
        }
    }
    if (minTop >= maxBottom || area == 0 || area > totalPixels * 3u / 5u) {
        return {0u, height, totalPixels, true};
    }
    const std::uint32_t rowBegin = minTop & ~1u;
    const std::uint32_t rowEnd = std::min(height, (maxBottom + 1u) & ~1u);
    return {rowBegin, rowEnd, std::min(area, totalPixels), false};
}

inline bool isLikelyUnpaintedTransitionFrame(std::span<const std::uint8_t> bgra,
                                             std::uint32_t width,
                                             std::uint32_t height,
                                             std::size_t pitch) noexcept {
    if (width < 64u || height < 64u || pitch < static_cast<std::size_t>(width) * 4u) {
        return false;
    }
    const std::size_t requiredBytes =
        pitch * static_cast<std::size_t>(height - 1u) + static_cast<std::size_t>(width) * 4u;
    if (bgra.size() < requiredBytes) {
        return false;
    }
    auto isBlackPixel = [&](std::uint32_t x, std::uint32_t y) noexcept -> bool {
        const std::size_t offset =
            static_cast<std::size_t>(y) * pitch + static_cast<std::size_t>(x) * 4u;
        return bgra[offset] == 0u && bgra[offset + 1u] == 0u && bgra[offset + 2u] == 0u;
    };

    constexpr std::array<std::uint32_t, 4> kInteriorPercents{15u, 35u, 55u, 75u};
    bool interiorAllBlack = true;
    bool interiorHasColor = false;
    for (const auto py : kInteriorPercents) {
        const std::uint32_t y = (height * py) / 100u;
        for (const auto px : kInteriorPercents) {
            if (!isBlackPixel((width * px) / 100u, y)) {
                interiorAllBlack = false;
                interiorHasColor = true;
            }
        }
    }

    constexpr std::array<std::uint32_t, 6> kStripPercents{15u, 30u, 45u, 60u, 75u, 85u};
    bool rightAllBlack = true;
    const std::uint32_t rightX = width - 4u;
    for (const auto py : kStripPercents) {
        if (!isBlackPixel(rightX, (height * py) / 100u)) {
            rightAllBlack = false;
            break;
        }
    }
    bool bottomEdgeAllBlack = true;
    const std::uint32_t bottomY = height - 4u;
    for (const auto px : kStripPercents) {
        if (!isBlackPixel((width * px) / 100u, bottomY)) {
            bottomEdgeAllBlack = false;
            break;
        }
    }
    bool taskbarAllBlack = true;
    const std::uint32_t taskbarY = height - 12u;
    for (const auto px : kStripPercents) {
        if (!isBlackPixel((width * px) / 100u, taskbarY)) {
            taskbarAllBlack = false;
            break;
        }
    }

    if (interiorAllBlack && rightAllBlack && bottomEdgeAllBlack && taskbarAllBlack) {
        return true;
    }
    if (interiorAllBlack && (!bottomEdgeAllBlack || !taskbarAllBlack)) {
        return true;
    }
    if (interiorHasColor && rightAllBlack && bottomEdgeAllBlack) {
        return true;
    }
    return false;
}

struct SlotSnapshot {
    std::uint64_t frameSeq = 0;
    std::uint64_t qpcTicks = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t pitch = 0;
    std::uint32_t format = 0;
    std::uint32_t dirtyRowBegin = 0;
    std::uint32_t dirtyRowEnd = 0;
    std::uint64_t changedPixels = 0;
    std::uint32_t fullFrame = 1;
    std::uint32_t inSystemMemory = 0;
    std::uint32_t acquireMicroseconds = 0;
    std::uint32_t copyMicroseconds = 0;
};

struct SlotMetadata {
    std::atomic<std::uint64_t> writeSeq{0};
    std::uint64_t frameSeq = 0;
    std::uint64_t qpcTicks = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t pitch = 0;
    std::uint32_t format = 0;
    std::uint32_t dirtyRowBegin = 0;
    std::uint32_t dirtyRowEnd = 0;
    std::uint64_t changedPixels = 0;
    std::uint32_t fullFrame = 1;
    std::uint32_t inSystemMemory = 0;
    std::uint32_t acquireMicroseconds = 0;
    std::uint32_t copyMicroseconds = 0;

    SlotSnapshot snapshot() const noexcept {
        return SlotSnapshot{
            frameSeq, qpcTicks, width, height, pitch, format,
            dirtyRowBegin, dirtyRowEnd, changedPixels, fullFrame,
            inSystemMemory, acquireMicroseconds, copyMicroseconds};
    }
};

struct SharedHeader {
    std::atomic<std::uint32_t> magic{0};
    std::atomic<std::uint32_t> version{0};
    std::atomic<std::uint32_t> activeSlot{0};
    std::atomic<std::uint32_t> driverActive{0};
    std::atomic<std::uint32_t> inSystemMemory{0};
    std::atomic<std::uint32_t> width{0};
    std::atomic<std::uint32_t> height{0};
    std::atomic<std::uint32_t> reserved{0};
    std::atomic<std::uint64_t> frameSeq{0};
    std::atomic<std::uint64_t> heartbeatQpc{0};
    std::atomic<std::uint32_t> requestedWidth{0};
    std::atomic<std::uint32_t> requestedHeight{0};
    std::atomic<std::uint32_t> requestedModeSeq{0};
    std::atomic<std::uint32_t> appliedModeSeq{0};
    SlotMetadata slots[kSlotCount]{};
};

struct SharedRegion {
    SharedHeader header{};
    std::uint8_t pixels[kSlotCount][kMaxFrameBytes];
};

static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);

} // namespace ultraterimal::agent::idd
