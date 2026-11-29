#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "video_color.protocol.h"

namespace ultraterimal::agent {
struct YuvRowRange {
    std::uint32_t begin = 0;
    std::uint32_t end = 0;

    bool empty() const noexcept { return begin >= end; }
    std::uint32_t height() const noexcept { return end > begin ? end - begin : 0u; }
};

struct YuvFrameBuffer {
    std::vector<std::uint8_t> bytes;
    std::uint64_t epoch = 0, serial = 0;
    std::uint32_t width = 0, height = 0;
    std::uint32_t dirtyRowBegin = 0, dirtyRowEnd = 0;
    bool hasDirtyBand = false;
    VideoPixelFormat format = VideoPixelFormat::kI420;

    void resetMetadata() noexcept {
        epoch = serial = 0;
        width = height = 0;
        dirtyRowBegin = dirtyRowEnd = 0;
        hasDirtyBand = false;
    }
};

class YuvFrameCache {
  public:
    void clearMetadata() noexcept {
        for (auto& entry : slots_) {
            entry.resetMetadata();
        }
        activeSlot_ = 0;
    }

    std::size_t activeSlot() const noexcept { return activeSlot_; }
    void setActiveSlot(std::size_t slotIndex) noexcept {
        if (slotIndex < slots_.size()) {
            activeSlot_ = slotIndex;
        }
    }

    YuvFrameBuffer& slot(std::size_t slotIndex) noexcept { return slots_[slotIndex]; }
    const YuvFrameBuffer& slot(std::size_t slotIndex) const noexcept { return slots_[slotIndex]; }

    bool matchesGeometryAndSerial(std::size_t slotIndex, std::uint64_t epoch, std::uint64_t serial,
                                  std::uint32_t width, std::uint32_t height) const noexcept {
        if (slotIndex >= slots_.size()) {
            return false;
        }
        const auto& entry = slots_[slotIndex];
        return entry.epoch == epoch && entry.serial == serial &&
               entry.width == width && entry.height == height;
    }

    bool matchesFrame(std::size_t slotIndex, std::uint64_t epoch, std::uint64_t serial,
                      std::uint32_t width, std::uint32_t height, VideoPixelFormat format) const noexcept {
        if (slotIndex >= slots_.size()) {
            return false;
        }
        const auto yuvBytes = static_cast<std::size_t>(width) * height * 3 / 2;
        const auto& entry = slots_[slotIndex];
        return entry.bytes.size() >= yuvBytes &&
               matchesGeometryAndSerial(slotIndex, epoch, serial, width, height) &&
               entry.format == format;
    }

    YuvRowRange planConversionRange(std::size_t slotIndex, std::uint64_t epoch, std::uint64_t serial,
                                    std::uint32_t width, std::uint32_t height, VideoPixelFormat format,
                                    std::uint32_t dirtyRowBegin, std::uint32_t dirtyRowEnd,
                                    bool allowIncremental) const noexcept {
        if (slotIndex >= slots_.size() || !width || !height) {
            return {0, height};
        }
        const auto yuvBytes = static_cast<std::size_t>(width) * height * 3 / 2;
        const auto& target = slots_[slotIndex];
        const auto& other = slots_[1u - slotIndex];
        const bool sameSlot = target.bytes.size() >= yuvBytes &&
                              target.epoch == epoch &&
                              target.width == width &&
                              target.height == height &&
                              target.format == format;
        if (!sameSlot) {
            return {0, height};
        }
        if (target.serial == serial) {
            return {0, 0};
        }
        if (!allowIncremental || dirtyRowBegin > dirtyRowEnd || dirtyRowEnd > height) {
            return {0, height};
        }
        if (target.serial + 1 == serial) {
            return {dirtyRowBegin & ~1u, std::min(height, (dirtyRowEnd + 1u) & ~1u)};
        }
        if (target.serial + 2 == serial &&
            other.epoch == epoch &&
            other.width == width &&
            other.height == height &&
            other.format == format &&
            other.serial + 1 == serial &&
            other.hasDirtyBand) {
            const auto begin = std::min(dirtyRowBegin, other.dirtyRowBegin) & ~1u;
            const auto end = std::min(height, (std::max(dirtyRowEnd, other.dirtyRowEnd) + 1u) & ~1u);
            return {begin, end};
        }
        return {0, height};
    }

    bool convertDirect(std::size_t slotIndex, std::span<const std::uint8_t> bgra, std::size_t rowPitch,
                       std::uint32_t width, std::uint32_t height,
                       std::uint32_t dirtyRowBegin, std::uint32_t dirtyRowEnd,
                       std::uint64_t epoch, std::uint64_t serial, bool incremental, VideoPixelFormat format) {
        if (slotIndex >= slots_.size() || !width || !height) {
            return false;
        }
        const bool validBand = incremental && dirtyRowBegin <= dirtyRowEnd && dirtyRowEnd <= height;
        const auto range = planConversionRange(slotIndex, epoch, serial, width, height, format, dirtyRowBegin, dirtyRowEnd, validBand);
        auto& target = slots_[slotIndex];
        target.bytes.resize(static_cast<std::size_t>(width) * height * 3 / 2);
        if (!convertVideoPixelRows(bgra, rowPitch, width, height, range.begin, range.end, format, target.bytes)) {
            target.resetMetadata();
            return false;
        }
        commitMetadata(slotIndex, epoch, serial, width, height, format,
                       validBand ? dirtyRowBegin : 0u, validBand ? dirtyRowEnd : height, validBand);
        return true;
    }

    void commitMetadata(std::size_t slotIndex, std::uint64_t epoch, std::uint64_t serial,
                        std::uint32_t width, std::uint32_t height, VideoPixelFormat format,
                        std::uint32_t dirtyRowBegin, std::uint32_t dirtyRowEnd, bool validBand) noexcept {
        if (slotIndex >= slots_.size()) {
            return;
        }
        auto& target = slots_[slotIndex];
        target.epoch = epoch;
        target.serial = serial;
        target.width = width;
        target.height = height;
        target.format = format;
        target.hasDirtyBand = validBand && dirtyRowBegin <= dirtyRowEnd && dirtyRowEnd <= height;
        target.dirtyRowBegin = target.hasDirtyBand ? dirtyRowBegin : 0u;
        target.dirtyRowEnd = target.hasDirtyBand ? dirtyRowEnd : height;
    }

  private:
    std::array<YuvFrameBuffer, 2> slots_;
    std::size_t activeSlot_ = 0;
};
} // namespace ultraterimal::agent
