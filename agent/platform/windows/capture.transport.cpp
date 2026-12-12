#include "capture.transport.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#include <windows.h>

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include "capture_pixels.protocol.h"
#include "cursor.transport.h"
#include "desktop.transport.h"
#include "handle.types.h"
#include "idd/idd_shared.protocol.h"
#include "idd_capture.transport.h"
#include "idd_topology.transport.h"
#include "win32_platform.transport.h"

namespace ultraterimal::agent {
namespace {
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
std::atomic<std::uint64_t> nextCaptureEpoch{1};
std::uint32_t microseconds(Clock::time_point start, Clock::time_point end) {
    return static_cast<std::uint32_t>(std::clamp<std::int64_t>(std::chrono::duration_cast<std::chrono::microseconds>(end - start).count(), 0, 60000000));
}
double milliseconds(Clock::time_point start, Clock::time_point end) {
    return std::chrono::duration<double, std::milli>(end - start).count();
}
void require(HRESULT status, const char* operation) {
    if (status == DXGI_ERROR_ACCESS_LOST || status == DXGI_ERROR_DEVICE_REMOVED || status == DXGI_ERROR_DEVICE_RESET || status == DXGI_ERROR_SESSION_DISCONNECTED) {
        throw CaptureReset(wire::DesktopFault::CAPTURE_DEVICE_LOST);
    }
    if (status == E_ACCESSDENIED) {
        throw CaptureReset(wire::DesktopFault::CAPTURE_ACCESS_DENIED);
    }
    if (status == DXGI_ERROR_UNSUPPORTED) {
        throw CaptureReset(wire::DesktopFault::CAPTURE_UNSUPPORTED);
    }
    if (status == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE) {
        throw CaptureReset(wire::DesktopFault::CAPTURE_BUSY);
    }
    if (FAILED(status)) {
        throw std::system_error(static_cast<int>(status), std::system_category(), operation);
    }
}
struct AcquiredFrame {
    IDXGIOutputDuplication* duplication;
    void release() {
        if (duplication) {
            duplication->ReleaseFrame();
            duplication = nullptr;
        }
    }
    ~AcquiredFrame() { release(); }
};
struct MappedTexture {
    ID3D11DeviceContext* context;
    ID3D11Texture2D* texture;
    ~MappedTexture() { context->Unmap(texture, 0); }
};
struct MappedDesktop {
    IDXGIOutputDuplication* duplication;
    ~MappedDesktop() { duplication->UnMapDesktopSurface(); }
};
class DisplayActivity {
  public:
    DisplayActivity() {
        wchar_t description[] = L"Ultraterimal 远程桌面会话";
        REASON_CONTEXT reason{};
        reason.Version = POWER_REQUEST_CONTEXT_VERSION;
        reason.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
        reason.Reason.SimpleReasonString = description;
        request_.reset(PowerCreateRequest(&reason));
        if (request_) {
            (void)PowerSetRequest(request_.get(), PowerRequestSystemRequired);
            (void)PowerSetRequest(request_.get(), PowerRequestDisplayRequired);
        }
        wake(false);
    }
    ~DisplayActivity() {
        if (request_) {
            PowerClearRequest(request_.get(), PowerRequestDisplayRequired);
            PowerClearRequest(request_.get(), PowerRequestSystemRequired);
        }
    }
    void wake(bool nudgeCursor) noexcept {
        (void)SetThreadExecutionState(ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
        // After an unattended Sleeping (Idle) reboot (e.g. Windows Update),
        // Windows suppresses PowerRequestDisplayRequired alone until real or
        // synthetic HID input transitions the console out of UserAbsent.
        if (nudgeCursor) {
            INPUT forward{};
            forward.type = INPUT_MOUSE;
            forward.mi.dwFlags = MOUSEEVENTF_MOVE;
            forward.mi.dx = 1;
            (void)SendInput(1, &forward, sizeof(INPUT));
            INPUT back{};
            back.type = INPUT_MOUSE;
            back.mi.dwFlags = MOUSEEVENTF_MOVE;
            back.mi.dx = -1;
            (void)SendInput(1, &back, sizeof(INPUT));
        } else {
            INPUT input{};
            input.type = INPUT_MOUSE;
            input.mi.dwFlags = MOUSEEVENTF_MOVE;
            (void)SendInput(1, &input, sizeof(INPUT));
        }
    }

  private:
    UniqueHandle request_;
};

class StagingReadback {
  public:
    void resetStaging() noexcept {
        staging_.Reset();
        stagingSerial_ = 0;
    }
    void resetTracking() noexcept {
        lastReadbackSerial_ = 0;
        lastDirectSerial_ = 0;
        lastReadbackData_ = nullptr;
    }
    void recordReadback(std::uint64_t sourceSerial, const std::vector<std::uint8_t>& bgra) noexcept {
        lastReadbackSerial_ = sourceSerial;
        lastReadbackData_ = bgra.data();
    }

    void copyStagingPixels(ID3D11Device* device, ID3D11DeviceContext* context, const ComPtr<ID3D11Texture2D>& source, const D3D11_TEXTURE2D_DESC& textureDescription, std::uint64_t sourceSerial, CapturedFrame& frame, CaptureTiming* timing, AcquiredFrame* releaseBeforeMap = nullptr) {
        auto* target = ensureStaging(device, textureDescription);
        const auto copyStarted = timing ? Clock::now() : Clock::time_point{};
        context->CopyResource(target, source.Get());
        stagingSerial_ = sourceSerial;
        if (releaseBeforeMap) {
            context->Flush();
            releaseBeforeMap->release();
        }
        const auto mapStarted = timing ? Clock::now() : Clock::time_point{};
        D3D11_MAPPED_SUBRESOURCE mapped{};
        require(context->Map(target, 0, D3D11_MAP_READ, 0, &mapped), "Map desktop texture");
        const auto rowsStarted = timing ? Clock::now() : Clock::time_point{};
        Clock::time_point rowsEnded;
        {
            MappedTexture mapping{context, target};
            copyCapturePixels(frame.bgra, frame.width, frame.height, mapped.pData, mapped.RowPitch);
            rowsEnded = timing ? Clock::now() : Clock::time_point{};
        }
        if (timing) {
            timing->copyDispatchMilliseconds = milliseconds(copyStarted, mapStarted);
            timing->mapMilliseconds = milliseconds(mapStarted, rowsStarted);
            timing->rowCopyMilliseconds = milliseconds(rowsStarted, rowsEnded);
            timing->stages.mapMicroseconds = microseconds(mapStarted, rowsStarted);
            timing->stages.rowCopyMicroseconds = microseconds(rowsStarted, rowsEnded);
            if (timing->verifyWithStaging) {
                timing->matchedStaging = true;
            }
        }
    }

    void copyPixels(ID3D11Device* device, ID3D11DeviceContext* context, IDXGIOutputDuplication* duplication, const DXGI_OUTDUPL_DESC& description,
                    const ComPtr<ID3D11Texture2D>& source, const DXGI_OUTDUPL_FRAME_INFO* frameInfo, bool allowIncremental, std::uint64_t sourceSerial,
                    CapturedFrame& frame, std::vector<std::uint8_t>* reusablePixels, CaptureTiming* timing, AcquiredFrame* releaseBeforeMap = nullptr,
                    const DesktopCapture::DirectPixelConsumer* directConsumer = nullptr) {
        D3D11_TEXTURE2D_DESC textureDescription{};
        source->GetDesc(&textureDescription);
        const auto byteCount = static_cast<std::uint64_t>(textureDescription.Width) * textureDescription.Height * 4;
        if (!textureDescription.Width || !textureDescription.Height || byteCount > 64 * 1024 * 1024 || textureDescription.Format != DXGI_FORMAT_B8G8R8A8_UNORM ||
            textureDescription.Width != frame.width || textureDescription.Height != frame.height) {
            throw CaptureReset();
        }
        if (directConsumer && *directConsumer && !(timing && timing->verifyWithStaging)) {
            if (consumeDirectPixels(device, context, duplication, description, source, textureDescription, frameInfo, allowIncremental, sourceSerial, frame, timing, releaseBeforeMap, *directConsumer)) {
                return;
            }
        }
        lastDirectSerial_ = 0;
        std::uint64_t dirtyArea = 0;
        const bool incremental = allowIncremental && frameInfo && !(timing && timing->verifyWithStaging) && reusablePixels &&
                                 reusablePixels->size() == static_cast<std::size_t>(byteCount) && reusablePixels->data() == lastReadbackData_ &&
                                 sourceSerial == lastReadbackSerial_ + 1 && extractDirtyRects(duplication, *frameInfo, frame.width, frame.height, dirtyArea);
        if (reusablePixels) {
            frame.bgra.swap(*reusablePixels);
        }
        frame.bgra.resize(static_cast<std::size_t>(byteCount));
        frame.dirtyRowBegin = 0;
        frame.dirtyRowEnd = frame.height;
        frame.changedPixels = static_cast<std::uint64_t>(frame.width) * frame.height;
        if (incremental) {
            std::uint32_t minTop = frame.height;
            std::uint32_t maxBottom = 0;
            for (const auto& rect : dirtyRects_) {
                minTop = std::min(minTop, rect.top);
                maxBottom = std::max(maxBottom, rect.bottom);
            }
            frame.dirtyRowBegin = minTop & ~1u;
            frame.dirtyRowEnd = std::min(frame.height, (maxBottom + 1u) & ~1u);
            frame.changedPixels = std::min<std::uint64_t>(dirtyArea, static_cast<std::uint64_t>(frame.width) * frame.height);
            if (description.DesktopImageInSystemMemory && !(timing && timing->forceStaging)) {
                DXGI_MAPPED_RECT mapped{};
                const auto mapStarted = timing ? Clock::now() : Clock::time_point{};
                require(duplication->MapDesktopSurface(&mapped), "Map desktop surface");
                const auto rowsStarted = timing ? Clock::now() : Clock::time_point{};
                Clock::time_point rowsEnded;
                {
                    MappedDesktop mapping{duplication};
                    if (mapped.Pitch < 0) {
                        throw std::runtime_error("Invalid desktop row pitch");
                    }
                    copyCapturePixelRects(frame.bgra, frame.width, frame.height, mapped.pBits, static_cast<std::size_t>(mapped.Pitch), dirtyRects_);
                    rowsEnded = timing ? Clock::now() : Clock::time_point{};
                }
                if (timing) {
                    timing->mapMilliseconds = milliseconds(mapStarted, rowsStarted);
                    timing->rowCopyMilliseconds = milliseconds(rowsStarted, rowsEnded);
                    timing->stages.mapMicroseconds = microseconds(mapStarted, rowsStarted);
                    timing->stages.rowCopyMicroseconds = microseconds(rowsStarted, rowsEnded);
                }
            } else {
                copyStagingRects(device, context, source, textureDescription, sourceSerial, frame, timing, releaseBeforeMap);
            }
            recordReadback(sourceSerial, frame.bgra);
            return;
        }
        // DXGI can expose the duplicated desktop in system memory directly.
        // Avoid a redundant GPU copy and a blocking staging-texture Map in that case.
        if (description.DesktopImageInSystemMemory && !(timing && timing->forceStaging)) {
            DXGI_MAPPED_RECT mapped{};
            const auto mapStarted = timing ? Clock::now() : Clock::time_point{};
            require(duplication->MapDesktopSurface(&mapped), "Map desktop surface");
            const auto rowsStarted = timing ? Clock::now() : Clock::time_point{};
            Clock::time_point rowsEnded;
            {
                MappedDesktop mapping{duplication};
                if (mapped.Pitch < 0) {
                    throw std::runtime_error("Invalid desktop row pitch");
                }
                copyCapturePixels(frame.bgra, frame.width, frame.height, mapped.pBits, static_cast<std::size_t>(mapped.Pitch));
                rowsEnded = timing ? Clock::now() : Clock::time_point{};
            }
            if (timing) {
                timing->mapMilliseconds = milliseconds(mapStarted, rowsStarted);
                timing->rowCopyMilliseconds = milliseconds(rowsStarted, rowsEnded);
                timing->stages.mapMicroseconds = microseconds(mapStarted, rowsStarted);
                timing->stages.rowCopyMicroseconds = microseconds(rowsStarted, rowsEnded);
                if (timing->verifyWithStaging) {
                    CapturedFrame reference;
                    reference.width = frame.width;
                    reference.height = frame.height;
                    reference.bgra.resize(frame.bgra.size());
                    CaptureTiming stagingTiming;
                    copyStagingPixels(device, context, source, textureDescription, sourceSerial, reference, &stagingTiming);
                    timing->verificationStagingMapMilliseconds = stagingTiming.mapMilliseconds;
                    timing->verificationStagingRowCopyMilliseconds = stagingTiming.rowCopyMilliseconds;
                    timing->matchedStaging = reference.bgra == frame.bgra;
                    if (!timing->matchedStaging) {
                        throw std::runtime_error("DXGI desktop map disagrees with staging readback");
                    }
                }
            }
            recordReadback(sourceSerial, frame.bgra);
            return;
        }
        copyStagingPixels(device, context, source, textureDescription, sourceSerial, frame, timing, releaseBeforeMap);
        recordReadback(sourceSerial, frame.bgra);
    }

  private:
    bool extractDirtyRects(IDXGIOutputDuplication* duplication, const DXGI_OUTDUPL_FRAME_INFO& info, std::uint32_t width, std::uint32_t height, std::uint64_t& totalArea) {
        totalArea = 0;
        dirtyRects_.clear();
        if (!info.TotalMetadataBufferSize || info.TotalMetadataBufferSize > 256 * 1024) {
            return false;
        }
        metadataBuffer_.resize(info.TotalMetadataBufferSize);
        auto addClamped = [&](std::int64_t left, std::int64_t top, std::int64_t right, std::int64_t bottom) {
            const auto l = static_cast<std::uint32_t>(std::clamp<std::int64_t>(left, 0, width));
            const auto t = static_cast<std::uint32_t>(std::clamp<std::int64_t>(top, 0, height));
            const auto r = static_cast<std::uint32_t>(std::clamp<std::int64_t>(right, 0, width));
            const auto b = static_cast<std::uint32_t>(std::clamp<std::int64_t>(bottom, 0, height));
            if (l < r && t < b) {
                dirtyRects_.push_back({l, t, r, b});
                totalArea += static_cast<std::uint64_t>(r - l) * (b - t);
            }
        };
        UINT moveBytes = 0;
        if (FAILED(duplication->GetFrameMoveRects(static_cast<UINT>(metadataBuffer_.size()), reinterpret_cast<DXGI_OUTDUPL_MOVE_RECT*>(metadataBuffer_.data()), &moveBytes))) {
            return false;
        }
        const auto* moves = reinterpret_cast<const DXGI_OUTDUPL_MOVE_RECT*>(metadataBuffer_.data());
        const auto moveCount = moveBytes / sizeof(DXGI_OUTDUPL_MOVE_RECT);
        for (std::size_t index = 0; index < moveCount; ++index) {
            const auto& move = moves[index];
            const auto w = static_cast<std::int64_t>(move.DestinationRect.right) - move.DestinationRect.left;
            const auto h = static_cast<std::int64_t>(move.DestinationRect.bottom) - move.DestinationRect.top;
            addClamped(move.DestinationRect.left, move.DestinationRect.top, move.DestinationRect.right, move.DestinationRect.bottom);
            if (w > 0 && h > 0) {
                addClamped(move.SourcePoint.x, move.SourcePoint.y, static_cast<std::int64_t>(move.SourcePoint.x) + w, static_cast<std::int64_t>(move.SourcePoint.y) + h);
            }
        }
        UINT dirtyBytes = 0;
        if (FAILED(duplication->GetFrameDirtyRects(static_cast<UINT>(metadataBuffer_.size()), reinterpret_cast<RECT*>(metadataBuffer_.data()), &dirtyBytes))) {
            return false;
        }
        const auto* rects = reinterpret_cast<const RECT*>(metadataBuffer_.data());
        const auto rectCount = dirtyBytes / sizeof(RECT);
        for (std::size_t index = 0; index < rectCount; ++index) {
            addClamped(rects[index].left, rects[index].top, rects[index].right, rects[index].bottom);
        }
        return !dirtyRects_.empty() && dirtyRects_.size() <= 64 && totalArea <= static_cast<std::uint64_t>(width) * height * 3 / 5;
    }

    ID3D11Texture2D* ensureStaging(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& textureDescription) {
        D3D11_TEXTURE2D_DESC previous{};
        if (staging_) {
            staging_->GetDesc(&previous);
        }
        if (!staging_ || previous.Width != textureDescription.Width || previous.Height != textureDescription.Height) {
            staging_.Reset();
            stagingSerial_ = 0;
            auto stagingDescription = textureDescription;
            stagingDescription.BindFlags = 0;
            stagingDescription.MiscFlags = 0;
            stagingDescription.Usage = D3D11_USAGE_STAGING;
            stagingDescription.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            require(device->CreateTexture2D(&stagingDescription, nullptr, &staging_), "Create staging texture");
        }
        return staging_.Get();
    }

    void copyStagingRects(ID3D11Device* device, ID3D11DeviceContext* context, const ComPtr<ID3D11Texture2D>& source, const D3D11_TEXTURE2D_DESC& textureDescription, std::uint64_t sourceSerial, CapturedFrame& frame, CaptureTiming* timing, AcquiredFrame* releaseBeforeMap = nullptr) {
        auto* target = ensureStaging(device, textureDescription);
        const auto copyStarted = timing ? Clock::now() : Clock::time_point{};
        for (const auto& rect : dirtyRects_) {
            const D3D11_BOX box{rect.left, rect.top, 0, rect.right, rect.bottom, 1};
            context->CopySubresourceRegion(target, 0, rect.left, rect.top, 0, source.Get(), 0, &box);
        }
        stagingSerial_ = (stagingSerial_ != 0 && stagingSerial_ + 1 == sourceSerial) ? sourceSerial : 0;
        if (releaseBeforeMap) {
            context->Flush();
            releaseBeforeMap->release();
        }
        const auto mapStarted = timing ? Clock::now() : Clock::time_point{};
        D3D11_MAPPED_SUBRESOURCE mapped{};
        require(context->Map(target, 0, D3D11_MAP_READ, 0, &mapped), "Map desktop texture");
        const auto rowsStarted = timing ? Clock::now() : Clock::time_point{};
        Clock::time_point rowsEnded;
        {
            MappedTexture mapping{context, target};
            copyCapturePixelRects(frame.bgra, frame.width, frame.height, mapped.pData, mapped.RowPitch, dirtyRects_);
            rowsEnded = timing ? Clock::now() : Clock::time_point{};
        }
        if (timing) {
            timing->copyDispatchMilliseconds = milliseconds(copyStarted, mapStarted);
            timing->mapMilliseconds = milliseconds(mapStarted, rowsStarted);
            timing->rowCopyMilliseconds = milliseconds(rowsStarted, rowsEnded);
            timing->stages.mapMicroseconds = microseconds(mapStarted, rowsStarted);
            timing->stages.rowCopyMicroseconds = microseconds(rowsStarted, rowsEnded);
        }
    }

    bool consumeDirectPixels(ID3D11Device* device, ID3D11DeviceContext* context, IDXGIOutputDuplication* duplication, const DXGI_OUTDUPL_DESC& description,
                             const ComPtr<ID3D11Texture2D>& source, const D3D11_TEXTURE2D_DESC& textureDescription, const DXGI_OUTDUPL_FRAME_INFO* frameInfo,
                             bool allowIncremental, std::uint64_t sourceSerial, CapturedFrame& frame, CaptureTiming* timing, AcquiredFrame* releaseBeforeMap,
                             const DesktopCapture::DirectPixelConsumer& consumer) {
        std::uint64_t dirtyArea = 0;
        const bool incremental = allowIncremental && frameInfo && !(timing && timing->verifyWithStaging) &&
                                 sourceSerial == lastDirectSerial_ + 1 && extractDirtyRects(duplication, *frameInfo, frame.width, frame.height, dirtyArea);
        std::uint32_t rowBegin = 0;
        std::uint32_t rowEnd = frame.height;
        frame.dirtyRowBegin = 0;
        frame.dirtyRowEnd = frame.height;
        frame.changedPixels = static_cast<std::uint64_t>(frame.width) * frame.height;
        if (incremental) {
            std::uint32_t minTop = frame.height;
            std::uint32_t maxBottom = 0;
            for (const auto& rect : dirtyRects_) {
                minTop = std::min(minTop, rect.top);
                maxBottom = std::max(maxBottom, rect.bottom);
            }
            rowBegin = minTop & ~1u;
            rowEnd = std::min(frame.height, (maxBottom + 1u) & ~1u);
            frame.dirtyRowBegin = rowBegin;
            frame.dirtyRowEnd = rowEnd;
            frame.changedPixels = std::min<std::uint64_t>(dirtyArea, static_cast<std::uint64_t>(frame.width) * frame.height);
        }
        bool consumed = false;
        if (description.DesktopImageInSystemMemory && !(timing && timing->forceStaging)) {
            DXGI_MAPPED_RECT mapped{};
            const auto mapStarted = timing ? Clock::now() : Clock::time_point{};
            require(duplication->MapDesktopSurface(&mapped), "Map desktop surface");
            const auto rowsStarted = timing ? Clock::now() : Clock::time_point{};
            Clock::time_point rowsEnded;
            {
                MappedDesktop mapping{duplication};
                if (mapped.Pitch < 0) {
                    throw std::runtime_error("Invalid desktop row pitch");
                }
                const auto pitch = static_cast<std::size_t>(mapped.Pitch);
                consumed = consumer(std::span<const std::uint8_t>(mapped.pBits, pitch * frame.height), pitch,
                                    frame.width, frame.height, rowBegin, rowEnd, frame.captureEpoch, frame.sourceSerial, incremental);
                rowsEnded = timing ? Clock::now() : Clock::time_point{};
            }
            if (timing) {
                timing->mapMilliseconds = milliseconds(mapStarted, rowsStarted);
                timing->rowCopyMilliseconds = milliseconds(rowsStarted, rowsEnded);
                timing->stages.mapMicroseconds = microseconds(mapStarted, rowsStarted);
                timing->stages.rowCopyMicroseconds = microseconds(rowsStarted, rowsEnded);
            }
        } else {
            auto* target = ensureStaging(device, textureDescription);
            const bool targetContinuous = stagingSerial_ != 0 && stagingSerial_ + 1 == frame.sourceSerial;
            const bool stagingIncremental = incremental && targetContinuous && rowBegin < rowEnd;
            const auto copyStarted = timing ? Clock::now() : Clock::time_point{};
            if (stagingIncremental) {
                const D3D11_BOX box{0, rowBegin, 0, frame.width, rowEnd, 1};
                context->CopySubresourceRegion(target, 0, 0, rowBegin, 0, source.Get(), 0, &box);
            } else {
                context->CopyResource(target, source.Get());
            }
            stagingSerial_ = frame.sourceSerial;
            if (releaseBeforeMap) {
                context->Flush();
                releaseBeforeMap->release();
            }
            const auto mapStarted = timing ? Clock::now() : Clock::time_point{};
            D3D11_MAPPED_SUBRESOURCE mapped{};
            require(context->Map(target, 0, D3D11_MAP_READ, 0, &mapped), "Map desktop texture");
            const auto rowsStarted = timing ? Clock::now() : Clock::time_point{};
            Clock::time_point rowsEnded;
            {
                MappedTexture mapping{context, target};
                const auto pitch = static_cast<std::size_t>(mapped.RowPitch);
                consumed = consumer(std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(mapped.pData), pitch * frame.height), pitch,
                                    frame.width, frame.height, stagingIncremental ? rowBegin : 0u, stagingIncremental ? rowEnd : frame.height,
                                    frame.captureEpoch, frame.sourceSerial, stagingIncremental);
                rowsEnded = timing ? Clock::now() : Clock::time_point{};
            }
            if (timing) {
                timing->copyDispatchMilliseconds = milliseconds(copyStarted, mapStarted);
                timing->mapMilliseconds = milliseconds(mapStarted, rowsStarted);
                timing->rowCopyMilliseconds = milliseconds(rowsStarted, rowsEnded);
                timing->stages.mapMicroseconds = microseconds(mapStarted, rowsStarted);
                timing->stages.rowCopyMicroseconds = microseconds(rowsStarted, rowsEnded);
            }
        }
        if (consumed) {
            lastDirectSerial_ = sourceSerial;
            lastReadbackSerial_ = 0;
            lastReadbackData_ = nullptr;
            frame.bgra.clear();
        }
        return consumed;
    }

    ComPtr<ID3D11Texture2D> staging_;
    std::uint64_t stagingSerial_ = 0;
    std::uint64_t lastReadbackSerial_ = 0;
    std::uint64_t lastDirectSerial_ = 0;
    const std::uint8_t* lastReadbackData_ = nullptr;
    std::vector<std::uint8_t> metadataBuffer_;
    std::vector<CapturePixelRect> dirtyRects_;
};

class DxgiPointerTracker {
  public:
    void setAllowSuppression(bool allow) noexcept { allowCursorSuppression_ = allow; }

    void updateFromFrame(IDXGIOutputDuplication* duplication, const DXGI_OUTDUPL_FRAME_INFO& info) {
        if (info.LastMouseUpdateTime.QuadPart) {
            pointerPosition_ = info.PointerPosition;
        }
        if (info.PointerShapeBufferSize) {
            if (info.PointerShapeBufferSize > 4 * 1024 * 1024) {
                throw std::runtime_error("Pointer shape exceeds limit");
            }
            auto nextShape = std::make_shared<std::vector<std::uint8_t>>(info.PointerShapeBufferSize);
            UINT used = 0;
            require(duplication->GetFramePointerShape(info.PointerShapeBufferSize, nextShape->data(), &used, &pointerInfo_), "GetFramePointerShape");
            nextShape->resize(used);
            pointerShapeRef_ = std::move(nextShape);
            pointerShapeSerial_ = nextCursorShapeSerial();
        }
    }

    void applyToFrame(CapturedFrame& frame, const RECT& bounds) {
        frame.pointerVisible = pointerPosition_.Visible != FALSE;
        frame.pointerX = pointerPosition_.Position.x;
        frame.pointerY = pointerPosition_.Position.y;
        frame.pointerShape.clear();
        frame.pointerShapeRef = pointerShapeRef_;
        frame.pointerShapeSerial = pointerShapeSerial_;
        frame.pointerType = pointerInfo_.Type;
        frame.pointerWidth = pointerInfo_.Width;
        frame.pointerHeight = pointerInfo_.Height;
        frame.pointerPitch = pointerInfo_.Pitch;
        frame.hotspotX = pointerInfo_.HotSpot.x;
        frame.hotspotY = pointerInfo_.HotSpot.y;
        if (!frame.pointerVisible) {
            applyFallbackOnly(frame, bounds);
            return;
        }
        if (cursorSuppression_.active()) {
            // The driver may have sampled the transparent system cursor we installed.
            pointerShapeRef_.reset();
            pointerShapeSerial_ = 0;
            frame.pointerShapeRef.reset();
            frame.pointerShapeSerial = 0;
            cursorSuppression_.restore();
        }
        if (frame.pointerShapeBytes().empty()) {
            cursorSource_ = CursorSource::kWin32;
            cursorSuppression_.applyFallbackCursor(frame, bounds.left, bounds.top, false);
            return;
        }
        if (cursorSource_ != CursorSource::kDxgi) {
            cursorSuppression_.restore();
            cursorSource_ = CursorSource::kDxgi;
        }
    }

    void applyFallbackOnly(CapturedFrame& frame, const RECT& bounds) {
        cursorSource_ = CursorSource::kComposited;
        cursorSuppression_.applyFallbackCursor(frame, bounds.left, bounds.top, allowCursorSuppression_);
    }

    std::optional<CapturedFrame> pollCursorOnly(bool pixelsCaptured, std::uint32_t lastWidth, std::uint32_t lastHeight,
                                                const RECT& bounds, std::uint32_t rotation, std::uint64_t captureEpoch,
                                                std::uint64_t sourceSerial, const CaptureStageTiming& stages) {
        if (cursorSource_ == CursorSource::kDxgi || !pixelsCaptured || !lastWidth || !lastHeight) {
            return std::nullopt;
        }
        CapturedFrame cursorFrame;
        cursorFrame.width = lastWidth;
        cursorFrame.height = lastHeight;
        cursorFrame.desktopLeft = bounds.left;
        cursorFrame.desktopTop = bounds.top;
        cursorFrame.rotation = rotation;
        cursorFrame.captureEpoch = captureEpoch;
        cursorFrame.sourceSerial = sourceSerial;
        const bool allowSuppression = cursorSource_ == CursorSource::kComposited && allowCursorSuppression_;
        if (cursorSource_ == CursorSource::kWin32 && cursorSuppression_.active() && cursorSuppression_.restore()) {
            cursorSuppression_.applyFallbackCursor(cursorFrame, bounds.left, bounds.top, false);
        } else if (!cursorSuppression_.pollCursorChange(cursorFrame, bounds.left, bounds.top, allowSuppression)) {
            return std::nullopt;
        }
        cursorFrame.stageTiming = stages;
        return cursorFrame;
    }

  private:
    enum class CursorSource {
        kDxgi,
        kWin32,
        kComposited
    };

    DXGI_OUTDUPL_POINTER_SHAPE_INFO pointerInfo_{};
    DXGI_OUTDUPL_POINTER_POSITION pointerPosition_{};
    std::shared_ptr<const std::vector<std::uint8_t>> pointerShapeRef_;
    std::uint64_t pointerShapeSerial_ = 0;
    SystemCursorSuppression cursorSuppression_;
    CursorSource cursorSource_ = CursorSource::kDxgi;
    bool allowCursorSuppression_ = true;
};
} // namespace

struct DesktopCapture::State {
    std::optional<DisplayActivity> activity;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGIOutputDuplication> duplication;
    ComPtr<ID3D11Texture2D> latest;
    std::optional<CapturedFrame> deferred;
    DXGI_OUTDUPL_DESC description{};
    RECT bounds{};
    std::wstring displayName;
    std::uint64_t desktopGeneration = 0;
    const std::uint64_t captureEpoch = nextCaptureEpoch.fetch_add(1, std::memory_order_relaxed);
    std::uint64_t sourceSerial = 0;
    std::uint64_t latestSerial = 0;
    bool pixelsCaptured = false;
    std::uint32_t lastPixelsWidth = 0, lastPixelsHeight = 0;
    std::unique_ptr<IddSharedCapture> iddCapture;
    bool useIddPixels = false;
    Clock::time_point nextWakeAt = Clock::now() + std::chrono::milliseconds(300);
    unsigned wakeEscalations = 0;
    StagingReadback readback;
    DxgiPointerTracker pointer;
};

DesktopCapture::DesktopCapture(std::uint32_t displayIndex, bool preferIddTopology) : state_(std::make_unique<State>()) {
    ScopedDpiContext dpi;
    state_->pointer.setAllowSuppression(preferIddTopology);
    state_->desktopGeneration = requireInputDesktop();
    // Idle display power saving can leave DuplicateOutput waiting indefinitely
    // for its first frame. The request lives exactly as long as this capture.
    state_->activity.emplace();
    if (displayIndex == 0 && preferIddTopology) {
        (void)ensureIddPrimaryIfSoftwareDisplay();
    }
    ComPtr<IDXGIFactory1> factory;
    require(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
    ComPtr<IDXGIOutput1> selected;
    ComPtr<IDXGIAdapter1> selectedAdapter;
    const auto findAttachedOutput = [&]() {
        selected.Reset();
        selectedAdapter.Reset();
        std::uint32_t attachedIndex = 0;
        for (UINT i = 0; !selected; ++i) {
            ComPtr<IDXGIAdapter1> adapter;
            const auto adapterStatus = factory->EnumAdapters1(i, &adapter);
            if (adapterStatus == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            require(adapterStatus, "EnumAdapters1");
            for (UINT j = 0;; ++j) {
                ComPtr<IDXGIOutput> output;
                const auto status = adapter->EnumOutputs(j, &output);
                if (status == DXGI_ERROR_NOT_FOUND) {
                    break;
                }
                require(status, "EnumOutputs");
                DXGI_OUTPUT_DESC description{};
                require(output->GetDesc(&description), "GetDesc output");
                if (!description.AttachedToDesktop) {
                    continue;
                }
                if (attachedIndex++ == displayIndex) {
                    require(output.As(&selected), "IDXGIOutput1");
                    selectedAdapter = adapter;
                    break;
                }
            }
        }
    };
    findAttachedOutput();
    if (!selected && displayIndex == 0 && !preferIddTopology) {
        if (ensureIddPrimaryIfSoftwareDisplay()) {
            factory.Reset();
            require(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
            findAttachedOutput();
        }
    }
    if (!selected) {
        throw CaptureReset(wire::DesktopFault::DISPLAY_UNAVAILABLE);
    }
    DXGI_OUTPUT_DESC outputDescription{};
    require(selected->GetDesc(&outputDescription), "Get selected desktop bounds");
    state_->bounds = outputDescription.DesktopCoordinates;
    state_->displayName = outputDescription.DeviceName;
    if (isDisplayUltraterimalIdd(state_->displayName)) {
        const auto expectedW = static_cast<std::uint32_t>(std::max<LONG>(0, state_->bounds.right - state_->bounds.left));
        const auto expectedH = static_cast<std::uint32_t>(std::max<LONG>(0, state_->bounds.bottom - state_->bounds.top));
        auto idd = std::make_unique<IddSharedCapture>();
        bool iddReady = idd->waitForDriverReady(std::chrono::milliseconds(250), expectedW, expectedH) && idd->isActiveInSystemMemory();
        if (!iddReady) {
            if (state_->activity) {
                state_->activity->wake(true);
            }
            (void)InvalidateRect(nullptr, nullptr, FALSE);
            iddReady = idd->waitForDriverReady(std::chrono::milliseconds(500), expectedW, expectedH) && idd->isActiveInSystemMemory();
        }
        if (iddReady) {
            state_->iddCapture = std::move(idd);
            state_->useIddPixels = true;
            state_->description.DesktopImageInSystemMemory = TRUE;
            state_->description.Rotation = outputDescription.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED ? outputDescription.Rotation : DXGI_MODE_ROTATION_IDENTITY;
            return;
        }
        // Keep the SHM channel for custom resolution control and post-wake IDD promotion while DXGI handles pixel capture.
        state_->iddCapture = std::move(idd);
        state_->useIddPixels = false;
    }
    require(D3D11CreateDevice(selectedAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                              nullptr, 0, D3D11_SDK_VERSION, &state_->device, nullptr, &state_->context),
            "D3D11CreateDevice");
    const auto duplicationStatus = selected->DuplicateOutput(state_->device.Get(), &state_->duplication);
    // Mode/desktop transitions can temporarily deny duplication or leave the
    // output unsupported/unavailable. Use the owner's bounded recovery budget,
    // not a fatal session error or an unbounded retry inside this worker.
    if (duplicationStatus == E_ACCESSDENIED) {
        throw CaptureReset(wire::DesktopFault::CAPTURE_ACCESS_DENIED);
    }
    if (duplicationStatus == DXGI_ERROR_UNSUPPORTED) {
        throw CaptureReset(wire::DesktopFault::CAPTURE_UNSUPPORTED);
    }
    if (duplicationStatus == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE) {
        throw CaptureReset(wire::DesktopFault::CAPTURE_BUSY);
    }
    require(duplicationStatus, "DuplicateOutput (requires an accessible interactive desktop)");
    state_->duplication->GetDesc(&state_->description);
}
DesktopCapture::~DesktopCapture() = default;
bool DesktopCapture::customModeSupported() const noexcept {
    return state_->iddCapture != nullptr && state_->iddCapture->isDriverActive();
}
bool DesktopCapture::usingIddPixels() const noexcept {
    return state_->useIddPixels;
}
std::vector<DesktopCapture::DisplayMode> DesktopCapture::displayModes() const {
    ScopedDpiContext dpi;
    std::vector<DisplayMode> modes;
    DEVMODEW current{};
    current.dmSize = sizeof(current);
    if (!EnumDisplaySettingsW(state_->displayName.c_str(), ENUM_CURRENT_SETTINGS, &current)) {
        return modes;
    }
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    for (DWORD index = 0; index < 4096 && EnumDisplaySettingsW(state_->displayName.c_str(), index, &mode); ++index) {
        if (mode.dmPelsWidth < 16 || mode.dmPelsWidth > 4096 || mode.dmPelsHeight < 16 || mode.dmPelsHeight > 2160 ||
            mode.dmPelsWidth % 2 || mode.dmPelsHeight % 2 || mode.dmDisplayOrientation != current.dmDisplayOrientation || mode.dmBitsPerPel != current.dmBitsPerPel) {
            continue;
        }
        const DisplayMode value{mode.dmPelsWidth, mode.dmPelsHeight};
        if (std::ranges::none_of(modes, [value](const auto& entry) { return entry.width == value.width && entry.height == value.height; })) {
            modes.push_back(value);
            if (modes.size() == 128) {
                break;
            }
        }
    }
    std::ranges::sort(modes, [](const auto& left, const auto& right) { return left.width != right.width ? left.width < right.width : left.height < right.height; });
    return modes;
}
bool DesktopCapture::resize(std::uint32_t width, std::uint32_t height) {
    ScopedDpiContext dpi;
    if (requireInputDesktop() != state_->desktopGeneration) {
        throw CaptureReset();
    }
    auto hasMode = [&] {
        const auto modes = displayModes();
        return std::ranges::any_of(modes, [=](const auto& mode) { return mode.width == width && mode.height == height; });
    };
    if (!hasMode()) {
        if (!state_->iddCapture || !idd::isValidCustomMode(width, height) ||
            !state_->iddCapture->requestCustomMode(width, height, std::chrono::milliseconds(2500))) {
            return false;
        }
        // Re-arrival of the virtual monitor may briefly change display name or
        // activate the software fallback display; re-assert IDD primary and
        // refresh the GDI display name if needed.
        Sleep(150);
        (void)ensureIddPrimaryIfSoftwareDisplay(width, height);
        DISPLAY_DEVICEW dd{};
        dd.cb = sizeof(dd);
        for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &dd, 0); ++i) {
            if ((dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) != 0 && isUltraterimalIddAdapter(dd.DeviceString)) {
                state_->displayName = dd.DeviceName;
                break;
            }
            dd.cb = sizeof(dd);
        }
        const auto deadline = Clock::now() + std::chrono::milliseconds(1500);
        while (!hasMode() && Clock::now() < deadline) {
            Sleep(30);
        }
        if (!hasMode()) {
            return false;
        }
    }
    DEVMODEW current{};
    current.dmSize = sizeof(current);
    if (!EnumDisplaySettingsW(state_->displayName.c_str(), ENUM_CURRENT_SETTINGS, &current)) {
        return false;
    }
    if (current.dmPelsWidth == width && current.dmPelsHeight == height) {
        (void)RedrawWindow(nullptr, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
        return true;
    }
    // Preserve orientation, position, depth and refresh rate. The driver must
    // validate the complete mode before saving it for all users. Even an
    // unchanged current mode may still be a temporary, unsaved selection.
    current.dmPelsWidth = width;
    current.dmPelsHeight = height;
    if (ChangeDisplaySettingsExW(state_->displayName.c_str(), &current, nullptr, CDS_TEST, nullptr) != DISP_CHANGE_SUCCESSFUL) {
        return false;
    }
    current.dmFields |= DM_PELSWIDTH | DM_PELSHEIGHT;
    const DWORD applyFlags = state_->iddCapture ? 0U : (CDS_UPDATEREGISTRY | CDS_GLOBAL);
    if (ChangeDisplaySettingsExW(state_->displayName.c_str(), &current, nullptr, applyFlags, nullptr) != DISP_CHANGE_SUCCESSFUL) {
        return false;
    }
    (void)RedrawWindow(nullptr, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
    return true;
}
ID3D11Device* DesktopCapture::device() const { return state_->device.Get(); }
ID3D11Texture2D* DesktopCapture::texture() const {
    return state_->latest && state_->latestSerial == state_->sourceSerial ? state_->latest.Get() : nullptr;
}
void DesktopCapture::readTexture(CapturedFrame& frame, CaptureTiming* timing) {
    if (!state_->latest || state_->latestSerial != frame.sourceSerial || requireInputDesktop() != state_->desktopGeneration) {
        throw CaptureReset();
    }
    D3D11_TEXTURE2D_DESC description{};
    state_->latest->GetDesc(&description);
    if (description.Width != frame.width || description.Height != frame.height ||
        frame.sourceSerial != state_->sourceSerial || frame.captureEpoch != state_->captureEpoch) {
        throw CaptureReset();
    }
    frame.bgra.resize(static_cast<std::size_t>(frame.width) * frame.height * 4);
    CaptureTiming localTiming;
    if (!timing) {
        timing = &localTiming;
    }
    timing->stages.mapMicroseconds.reset();
    timing->stages.rowCopyMicroseconds.reset();
    state_->readback.copyStagingPixels(state_->device.Get(), state_->context.Get(), state_->latest, description, state_->sourceSerial, frame, timing);
    frame.dirtyRowBegin = 0;
    frame.dirtyRowEnd = frame.height;
    frame.changedPixels = static_cast<std::uint64_t>(frame.width) * frame.height;
    frame.stageTiming.mapMicroseconds = timing->stages.mapMicroseconds;
    frame.stageTiming.rowCopyMicroseconds = timing->stages.rowCopyMicroseconds;
    state_->deferred.reset();
    state_->pixelsCaptured = true;
    state_->lastPixelsWidth = frame.width;
    state_->lastPixelsHeight = frame.height;
    state_->readback.recordReadback(state_->sourceSerial, frame.bgra);
    if (requireInputDesktop() != state_->desktopGeneration) {
        throw CaptureReset();
    }
}
std::optional<CapturedFrame> DesktopCapture::nextFrame(std::chrono::milliseconds timeout, std::vector<std::uint8_t>* reusablePixels, CaptureTiming* timing, bool readPixels, bool retainTexture, const DirectPixelConsumer* directConsumer) {
    if (timeout.count() < 0 || timeout.count() > 5000) {
        throw std::invalid_argument("Capture wait must be between 0 and 5000 milliseconds");
    }
    if (requireInputDesktop() != state_->desktopGeneration) {
        throw CaptureReset();
    }
    CaptureTiming localTiming;
    if (!timing) {
        timing = &localTiming;
    }
    auto resetCaptureTiming = [&](bool inSysMem) {
        const bool forceStaging = timing->forceStaging;
        const bool verifyWithStaging = timing->verifyWithStaging;
        *timing = {};
        timing->forceStaging = forceStaging;
        timing->verifyWithStaging = verifyWithStaging;
        timing->desktopImageInSystemMemory = inSysMem;
    };
    auto pollCursorOnly = [&]() {
        return state_->pointer.pollCursorOnly(
            state_->pixelsCaptured, state_->lastPixelsWidth, state_->lastPixelsHeight,
            state_->bounds, static_cast<std::uint32_t>(state_->description.Rotation),
            state_->captureEpoch, state_->sourceSerial, timing->stages);
    };
    auto maybeEscalateInitialWake = [&]() {
        if (state_->pixelsCaptured || state_->wakeEscalations >= 4) {
            return;
        }
        const auto now = Clock::now();
        if (now < state_->nextWakeAt) {
            return;
        }
        ++state_->wakeEscalations;
        state_->nextWakeAt = now + std::chrono::milliseconds(500);
        if (state_->activity) {
            state_->activity->wake(true);
        }
        (void)InvalidateRect(nullptr, nullptr, FALSE);
        if (!state_->useIddPixels && state_->iddCapture && state_->iddCapture->isActiveInSystemMemory()) {
            throw CaptureReset();
        }
    };
    if (state_->useIddPixels && state_->iddCapture) {
        resetCaptureTiming(true);
        if (!readPixels) {
            return pollCursorOnly();
        }
        CapturedFrame frame;
        frame.desktopLeft = state_->bounds.left;
        frame.desktopTop = state_->bounds.top;
        const bool gotFrame = state_->iddCapture->acquireFrame(
            timeout, !state_->pixelsCaptured, state_->captureEpoch, state_->sourceSerial,
            frame, reusablePixels, timing, directConsumer);
        if (!gotFrame) {
            maybeEscalateInitialWake();
            return pollCursorOnly();
        }
        const auto expectedW = static_cast<std::uint32_t>(std::max<LONG>(0, state_->bounds.right - state_->bounds.left));
        const auto expectedH = static_cast<std::uint32_t>(std::max<LONG>(0, state_->bounds.bottom - state_->bounds.top));
        if (frame.width != expectedW || frame.height != expectedH) {
            throw CaptureReset();
        }
        state_->pointer.applyFallbackOnly(frame, state_->bounds);
        state_->pixelsCaptured = true;
        state_->lastPixelsWidth = frame.width;
        state_->lastPixelsHeight = frame.height;
        if (requireInputDesktop() != state_->desktopGeneration) {
            throw CaptureReset();
        }
        frame.stageTiming = timing->stages;
        return frame;
    }
    DXGI_OUTDUPL_FRAME_INFO info{};
    ComPtr<IDXGIResource> resource;
    resetCaptureTiming(state_->description.DesktopImageInSystemMemory != FALSE);
    const auto acquireStarted = timing ? Clock::now() : Clock::time_point{};
    const auto result = state_->duplication->AcquireNextFrame(static_cast<UINT>(timeout.count()), &info, &resource);
    if (timing) {
        const auto acquireEnded = Clock::now();
        timing->acquireMilliseconds = milliseconds(acquireStarted, acquireEnded);
        timing->stages.acquireWaitMicroseconds = microseconds(acquireStarted, acquireEnded);
    }
    if (result == DXGI_ERROR_WAIT_TIMEOUT) {
        if (readPixels && state_->deferred) {
            auto frame = std::move(*state_->deferred);
            state_->deferred.reset();
            if (reusablePixels) {
                frame.bgra.swap(*reusablePixels);
            }
            frame.bgra.resize(static_cast<std::size_t>(frame.width) * frame.height * 4);
            D3D11_TEXTURE2D_DESC description{};
            state_->latest->GetDesc(&description);
            state_->readback.copyStagingPixels(state_->device.Get(), state_->context.Get(), state_->latest, description, state_->sourceSerial, frame, timing);
            frame.dirtyRowBegin = 0;
            frame.dirtyRowEnd = frame.height;
            frame.changedPixels = static_cast<std::uint64_t>(frame.width) * frame.height;
            state_->pixelsCaptured = true;
            state_->lastPixelsWidth = frame.width;
            state_->lastPixelsHeight = frame.height;
            state_->readback.recordReadback(state_->sourceSerial, frame.bgra);
            if (requireInputDesktop() != state_->desktopGeneration) {
                throw CaptureReset();
            }
            frame.stageTiming = timing->stages;
            return frame;
        }
        maybeEscalateInitialWake();
        return pollCursorOnly();
    }
    require(result, "AcquireNextFrame (recreate capture after access loss)");
    AcquiredFrame acquired{state_->duplication.Get()};
    ComPtr<ID3D11Texture2D> source;
    require(resource.As(&source), "Desktop texture");
    D3D11_TEXTURE2D_DESC description{};
    source->GetDesc(&description);
    const auto byteCount = static_cast<std::uint64_t>(description.Width) * description.Height * 4;
    if (!description.Width || !description.Height || byteCount > 64 * 1024 * 1024 || description.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
        throw std::runtime_error("Unsupported desktop texture dimensions or format");
    }
    CapturedFrame frame;
    frame.width = description.Width;
    frame.height = description.Height;
    frame.desktopLeft = state_->bounds.left;
    frame.desktopTop = state_->bounds.top;
    frame.rotation = static_cast<std::uint32_t>(state_->description.Rotation);
    frame.captureTicks = static_cast<std::uint64_t>(info.LastPresentTime.QuadPart);
    // DXGI reports cursor changes independently. Avoid a GPU readback, map
    // synchronization and a full-frame allocation/copy for those updates.
    const bool desktopUpdated = (!state_->pixelsCaptured && !state_->deferred) || info.LastPresentTime.QuadPart != 0;
    if (desktopUpdated) {
        if (state_->sourceSerial == std::numeric_limits<std::uint64_t>::max()) {
            throw CaptureReset();
        }
        ++state_->sourceSerial;
    }
    frame.captureEpoch = state_->captureEpoch;
    frame.sourceSerial = state_->sourceSerial;
    // A CPU encoder already owns the pixels after readback. Keep a GPU copy
    // only when requested, deferred, or new geometry may select a GPU encoder.
    const bool geometryChanged = description.Width != state_->lastPixelsWidth || description.Height != state_->lastPixelsHeight;
    if ((!readPixels || retainTexture || geometryChanged) && desktopUpdated) {
        D3D11_TEXTURE2D_DESC previous{};
        if (state_->latest) {
            state_->latest->GetDesc(&previous);
        }
        if (!state_->latest || previous.Width != description.Width || previous.Height != description.Height) {
            state_->latest.Reset();
            state_->latestSerial = 0;
            state_->readback.resetStaging();
            auto latestDescription = description;
            latestDescription.Usage = D3D11_USAGE_DEFAULT;
            latestDescription.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            latestDescription.CPUAccessFlags = 0;
            latestDescription.MiscFlags = 0;
            require(state_->device->CreateTexture2D(&latestDescription, nullptr, &state_->latest), "Create latest desktop texture");
        }
        state_->context->CopyResource(state_->latest.Get(), source.Get());
        state_->latestSerial = state_->sourceSerial;
    } else if (desktopUpdated) {
        state_->latestSerial = 0;
    }
    state_->pointer.updateFromFrame(state_->duplication.Get(), info);
    state_->pointer.applyToFrame(frame, state_->bounds);
    if (readPixels && (desktopUpdated || state_->deferred)) {
        const bool hadDeferred = state_->deferred.has_value();
        if (hadDeferred && !frame.captureTicks) {
            frame.captureTicks = state_->deferred->captureTicks;
        }
        const DesktopCapture::DirectPixelConsumer* activeDirect = (directConsumer && *directConsumer && !DesktopCursor::requiresBackground(frame)) ? directConsumer : nullptr;
        state_->readback.copyPixels(state_->device.Get(), state_->context.Get(), state_->duplication.Get(), state_->description,
                                    source, &info, desktopUpdated && !hadDeferred && !geometryChanged, state_->sourceSerial,
                                    frame, reusablePixels, timing, &acquired, activeDirect);
        state_->deferred.reset();
        state_->pixelsCaptured = true;
        state_->lastPixelsWidth = frame.width;
        state_->lastPixelsHeight = frame.height;
    } else if (!readPixels && desktopUpdated) {
        // ReleaseFrame invalidates the acquired resource. Own exactly one GPU
        // snapshot before releasing it; replace raw pixels, never encoded AVC.
        state_->pixelsCaptured = false;
        state_->readback.resetTracking();
    }
    if (!readPixels && (desktopUpdated || state_->deferred)) {
        const auto present = frame.captureTicks ? frame.captureTicks : state_->deferred ? state_->deferred->captureTicks
                                                                                        : 0;
        state_->deferred = frame;
        state_->deferred->captureTicks = present;
    }
    // Do not publish pixels from a desktop that changed during acquisition.
    if (requireInputDesktop() != state_->desktopGeneration) {
        throw CaptureReset();
    }
    frame.stageTiming = timing->stages;
    return frame;
}
} // namespace ultraterimal::agent
