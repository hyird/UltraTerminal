// clang-format off
#define NOMINMAX
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <wdf.h>
#include <iddcx.h>
#include <d3d11_2.h>
#include <dxgi1_5.h>
#include <wrl/client.h>
// clang-format on

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <thread>
#include <vector>

#include "idd_control.protocol.h"
#include "idd_shared.protocol.h"

#ifndef IDD_STRUCTURE_SIZE
#define IDD_STRUCTURE_SIZE(StructName) static_cast<ULONG>(sizeof(StructName))
#endif

using Microsoft::WRL::ComPtr;
using namespace ultraterimal::agent::idd;

namespace {

struct DisplayModeSpec {
    UINT width;
    UINT height;
    UINT vSync;
};

constexpr DisplayModeSpec kModes[] = {
    {1920, 1080, 60},
    {1280, 720, 60},
    {1280, 800, 60},
    {1366, 768, 60},
    {1440, 900, 60},
    {1600, 900, 60},
    {1680, 1050, 60},
    {1280, 1024, 60},
    {1024, 768, 60},
    {2560, 1440, 60},
    {3840, 2160, 60},
};

std::mutex gCustomModeMutex;
DisplayModeSpec gCustomMode{0, 0, 60};

struct ActiveModeList {
    std::array<DisplayModeSpec, std::size(kModes) + 1> items{};
    std::size_t count = 0;

    std::size_t size() const noexcept { return count; }
    const DisplayModeSpec& operator[](std::size_t index) const noexcept { return items[index]; }
};

ActiveModeList collectActiveModes() {
    ActiveModeList result{};
    {
        std::lock_guard lock(gCustomModeMutex);
        if (isValidCustomMode(gCustomMode.width, gCustomMode.height)) {
            result.items[result.count++] = gCustomMode;
        }
    }
    for (const auto& m : kModes) {
        bool exists = false;
        for (std::size_t i = 0; i < result.count; ++i) {
            if (result.items[i].width == m.width && result.items[i].height == m.height) {
                exists = true;
                break;
            }
        }
        if (!exists) {
            result.items[result.count++] = m;
        }
    }
    return result;
}

void fillSignalInfo(DISPLAYCONFIG_VIDEO_SIGNAL_INFO& mode, UINT width, UINT height, UINT vSync, UINT vSyncDivider) {
    mode = {};
    mode.totalSize.cx = width;
    mode.totalSize.cy = height;
    mode.activeSize.cx = width;
    mode.activeSize.cy = height;
    mode.AdditionalSignalInfo.vSyncFreqDivider = vSyncDivider;
    mode.AdditionalSignalInfo.videoStandard = 255;
    mode.vSyncFreq.Numerator = vSync;
    mode.vSyncFreq.Denominator = 1;
    mode.hSyncFreq.Numerator = vSync * height;
    mode.hSyncFreq.Denominator = 1;
    mode.pixelRate = static_cast<UINT64>(vSync) * width * height;
    mode.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
}

IDDCX_MONITOR_MODE createMonitorMode(UINT width, UINT height, UINT vSync) {
    IDDCX_MONITOR_MODE mode{};
    mode.Size = IDD_STRUCTURE_SIZE(IDDCX_MONITOR_MODE);
    mode.Origin = IDDCX_MONITOR_MODE_ORIGIN_DRIVER;
    // IddCx requires vSyncFreqDivider == 0 for IDDCX_MONITOR_MODE.
    fillSignalInfo(mode.MonitorVideoSignalInfo, width, height, vSync, 0);
    return mode;
}

IDDCX_TARGET_MODE createTargetMode(UINT width, UINT height, UINT vSync) {
    IDDCX_TARGET_MODE mode{};
    mode.Size = IDD_STRUCTURE_SIZE(IDDCX_TARGET_MODE);
    // IddCx requires vSyncFreqDivider != 0 for IDDCX_TARGET_MODE.
    fillSignalInfo(mode.TargetVideoSignalInfo.targetVideoSignalInfo, width, height, vSync, 1);
    return mode;
}

std::uint64_t queryQpcTicks() noexcept {
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    return static_cast<std::uint64_t>(qpc.QuadPart);
}

class SharedMemoryPublisher {
  public:
    SharedMemoryPublisher() noexcept {
        slotPendingDirty_.fill(DirtyBand{0u, 0u, 0u, true});
    }
    ~SharedMemoryPublisher() { close(); }
    SharedMemoryPublisher(const SharedMemoryPublisher&) = delete;
    SharedMemoryPublisher& operator=(const SharedMemoryPublisher&) = delete;

    void ensureOpen() noexcept {
        if (header_) {
            return;
        }
        mapping_ = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, kShmName);
        if (!mapping_) {
            return;
        }
        auto* view = MapViewOfFile(mapping_, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(SharedRegion));
        if (!view) {
            CloseHandle(mapping_);
            mapping_ = nullptr;
            return;
        }
        auto* region = static_cast<SharedRegion*>(view);
        if (region->header.version.load(std::memory_order_acquire) != kShmVersion ||
            region->header.magic.load(std::memory_order_relaxed) != kShmMagic) {
            UnmapViewOfFile(view);
            close();
            return;
        }
        region_ = region;
        header_ = &region_->header;
        event_ = OpenEventW(EVENT_MODIFY_STATE, FALSE, kEventName);
    }

    bool needsInitialFrame() noexcept {
        ensureOpen();
        return header_ && header_->frameSeq.load(std::memory_order_acquire) == 0;
    }

    bool hasPublishedFrame() const noexcept {
        return header_ && header_->frameSeq.load(std::memory_order_relaxed) != 0;
    }

    void markActive(bool active, bool inSysMem) noexcept {
        ensureOpen();
        if (!header_) {
            return;
        }
        header_->inSystemMemory.store(inSysMem ? 1u : 0u, std::memory_order_relaxed);
        header_->heartbeatQpc.store(queryQpcTicks(), std::memory_order_relaxed);
        const auto previous = header_->driverActive.exchange(active ? 1u : 0u, std::memory_order_acq_rel);
        if (previous == 0u && active && event_) {
            SetEvent(event_);
        }
    }

    void close() noexcept {
        if (header_) {
            header_->driverActive.store(0u, std::memory_order_release);
            UnmapViewOfFile(header_);
            header_ = nullptr;
            region_ = nullptr;
        }
        if (mapping_) {
            CloseHandle(mapping_);
            mapping_ = nullptr;
        }
        if (event_) {
            CloseHandle(event_);
            event_ = nullptr;
        }
        slotPendingDirty_.fill(DirtyBand{0u, 0u, 0u, true});
        lastWidth_ = 0;
        lastHeight_ = 0;
        lastFormat_ = DXGI_FORMAT_UNKNOWN;
    }

    bool publish(const void* src, UINT width, UINT height, UINT pitch, DXGI_FORMAT format,
                 bool inSysMem, const DirtyBand& dirty) noexcept {
        ensureOpen();
        if (!region_ || !src || !width || !height || width > kMaxWidth || height > kMaxHeight ||
            format != DXGI_FORMAT_B8G8R8A8_UNORM) {
            return false;
        }
        const std::size_t rowBytes = static_cast<std::size_t>(width) * 4u;
        const std::size_t totalBytes = rowBytes * height;
        if (totalBytes > kMaxFrameBytes || pitch < rowBytes) {
            return false;
        }
        if (lastWidth_ != width || lastHeight_ != height || lastFormat_ != format || dirty.fullFrame) {
            for (auto& band : slotPendingDirty_) {
                band = {0u, height, static_cast<std::uint64_t>(width) * height, true};
            }
            lastWidth_ = width;
            lastHeight_ = height;
            lastFormat_ = format;
        } else {
            const std::uint32_t dBegin = std::min(dirty.rowBegin, height);
            const std::uint32_t dEnd = std::min(dirty.rowEnd, height);
            for (auto& band : slotPendingDirty_) {
                if (band.fullFrame) {
                    continue;
                }
                if (band.rowBegin >= band.rowEnd) {
                    band.rowBegin = dBegin;
                    band.rowEnd = dEnd;
                } else {
                    band.rowBegin = std::min(band.rowBegin, dBegin);
                    band.rowEnd = std::max(band.rowEnd, dEnd);
                }
            }
        }
        const std::uint32_t currentSlot = region_->header.activeSlot.load(std::memory_order_relaxed) % kSlotCount;
        const std::uint32_t nextSlot = (currentSlot + 1u) % kSlotCount;
        const DirtyBand copyBand = slotPendingDirty_[nextSlot];
        slotPendingDirty_[nextSlot] = {height, 0u, 0u, false};
        const std::uint32_t copyBegin = copyBand.fullFrame ? 0u : std::min(copyBand.rowBegin, height);
        const std::uint32_t copyEnd = copyBand.fullFrame ? height : std::min(copyBand.rowEnd, height);

        auto& slot = region_->header.slots[nextSlot];
        slot.writeSeq.fetch_add(1u, std::memory_order_acq_rel);
        std::atomic_thread_fence(std::memory_order_release);

        auto* dst = region_->pixels[nextSlot];
        if (copyBegin < copyEnd) {
            const auto* srcBytes = static_cast<const std::uint8_t*>(src);
            if (pitch == rowBytes) {
                const std::size_t offset = static_cast<std::size_t>(copyBegin) * rowBytes;
                std::memcpy(dst + offset, srcBytes + offset, static_cast<std::size_t>(copyEnd - copyBegin) * rowBytes);
            } else {
                for (UINT y = copyBegin; y < copyEnd; ++y) {
                    std::memcpy(dst + static_cast<std::size_t>(y) * rowBytes,
                                srcBytes + static_cast<std::size_t>(y) * pitch, rowBytes);
                }
            }
        }
        const auto ticks = queryQpcTicks();
        const auto seq = region_->header.frameSeq.load(std::memory_order_relaxed) + 1u;
        slot.frameSeq = seq;
        slot.qpcTicks = ticks;
        slot.width = width;
        slot.height = height;
        slot.pitch = static_cast<std::uint32_t>(rowBytes);
        slot.format = static_cast<std::uint32_t>(format);
        slot.dirtyRowBegin = dirty.rowBegin;
        slot.dirtyRowEnd = dirty.rowEnd;
        slot.changedPixels = dirty.changedPixels;
        slot.fullFrame = dirty.fullFrame ? 1u : 0u;
        slot.inSystemMemory = inSysMem ? 1u : 0u;
        slot.writeSeq.fetch_add(1u, std::memory_order_release);

        region_->header.width.store(width, std::memory_order_relaxed);
        region_->header.height.store(height, std::memory_order_relaxed);
        region_->header.inSystemMemory.store(inSysMem ? 1u : 0u, std::memory_order_relaxed);
        region_->header.heartbeatQpc.store(ticks, std::memory_order_relaxed);
        region_->header.driverActive.store(1u, std::memory_order_relaxed);
        region_->header.activeSlot.store(nextSlot, std::memory_order_release);
        region_->header.frameSeq.store(seq, std::memory_order_release);
        if (event_) {
            SetEvent(event_);
        }
        return true;
    }

  private:
    HANDLE mapping_ = nullptr;
    HANDLE event_ = nullptr;
    SharedHeader* header_ = nullptr;
    SharedRegion* region_ = nullptr;
    std::array<DirtyBand, kSlotCount> slotPendingDirty_{};
    UINT lastWidth_ = 0;
    UINT lastHeight_ = 0;
    DXGI_FORMAT lastFormat_ = DXGI_FORMAT_UNKNOWN;
};

class SwapChainProcessor {
  public:
    SwapChainProcessor(IDDCX_SWAPCHAIN swapChain, HANDLE availableEvent, LUID adapterLuid)
        : swapChain_(swapChain), availableEvent_(availableEvent), adapterLuid_(adapterLuid) {
        stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!stopEvent_) {
            if (swapChain_) {
                WdfObjectDelete(swapChain_);
                swapChain_ = nullptr;
            }
            throw std::bad_alloc();
        }
        try {
            thread_ = std::thread([this] { run(); });
        } catch (...) {
            CloseHandle(stopEvent_);
            stopEvent_ = nullptr;
            if (swapChain_) {
                WdfObjectDelete(swapChain_);
                swapChain_ = nullptr;
            }
            throw;
        }
    }
    ~SwapChainProcessor() {
        if (stopEvent_) {
            SetEvent(stopEvent_);
        }
        if (thread_.joinable()) {
            thread_.join();
        }
        if (stopEvent_) {
            CloseHandle(stopEvent_);
        }
    }
    SwapChainProcessor(const SwapChainProcessor&) = delete;
    SwapChainProcessor& operator=(const SwapChainProcessor&) = delete;

  private:
    DirtyBand queryDirtyBand(UINT dirtyCount, UINT width, UINT height) noexcept {
        if (dirtyCount == 0 || dirtyCount > rectScratch_.size()) {
            return {0u, height, static_cast<std::uint64_t>(width) * height, true};
        }
        IDARG_IN_GETDIRTYRECTS in{};
        in.DirtyRectInCount = dirtyCount;
        in.pDirtyRects = rectScratch_.data();
        IDARG_OUT_GETDIRTYRECTS out{};
        if (FAILED(IddCxSwapChainGetDirtyRects(swapChain_, &in, &out)) || out.DirtyRectOutCount == 0) {
            return {0u, height, static_cast<std::uint64_t>(width) * height, true};
        }
        const auto count = std::min<UINT>(out.DirtyRectOutCount, dirtyCount);
        for (UINT i = 0; i < count; ++i) {
            dirtyScratch_[i] = {rectScratch_[i].left, rectScratch_[i].top, rectScratch_[i].right, rectScratch_[i].bottom};
        }
        return computeDirtyBand(width, height, std::span<const DirtyRect>(dirtyScratch_.data(), count));
    }

    void run() noexcept {
        struct SwapChainRelease {
            IDDCX_SWAPCHAIN handle = nullptr;
            ~SwapChainRelease() {
                if (handle) {
                    WdfObjectDelete(handle);
                }
            }
        } swapChainGuard{swapChain_};

        ComPtr<IDXGIFactory5> factory;
        ComPtr<IDXGIAdapter1> adapter;
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext> context;
        auto trySetDevice = [&](ComPtr<ID3D11Device>& dev) -> bool {
            if (!dev) {
                return false;
            }
            ComPtr<IDXGIDevice> dxgiDevice;
            if (FAILED(dev.As(&dxgiDevice))) {
                return false;
            }
            IDARG_IN_SWAPCHAINSETDEVICE setDevice{};
            setDevice.pDevice = dxgiDevice.Get();
            return SUCCEEDED(IddCxSwapChainSetDevice(swapChain_, &setDevice));
        };

        bool deviceBound = false;
        if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) {
            if (SUCCEEDED(factory->EnumAdapterByLuid(adapterLuid_, IID_PPV_ARGS(&adapter))) && adapter) {
                if (SUCCEEDED(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                                D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                                                &device, nullptr, &context))) {
                    deviceBound = trySetDevice(device);
                }
            }
        }
        if (!deviceBound) {
            device.Reset();
            context.Reset();
            if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                                            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                                            &device, nullptr, &context))) {
                deviceBound = trySetDevice(device);
            }
        }
        if (!deviceBound) {
            return;
        }
        BOOL inSysMem = FALSE;
#if IDDCX_VERSION_MINOR >= 6
        const bool hasSysMemApi =
            IDD_IS_FUNCTION_AVAILABLE(IddCxSwapChainInSystemMemory) &&
            IDD_IS_FUNCTION_AVAILABLE(IddCxSwapChainReleaseAndAcquireSystemBuffer);
        if (hasSysMemApi) {
            (void)IddCxSwapChainInSystemMemory(swapChain_, &inSysMem);
        }
#endif
        SharedMemoryPublisher publisher;
        publisher.markActive(true, inSysMem != FALSE);
        std::vector<std::uint8_t> cachedFrame;
        UINT cachedWidth = 0;
        UINT cachedHeight = 0;
        DXGI_FORMAT cachedFormat = DXGI_FORMAT_UNKNOWN;

        auto cacheFrameOnce = [&](const void* src, UINT width, UINT height, UINT pitch, DXGI_FORMAT format) {
            if (!cachedFrame.empty() || !src || !width || !height || format != DXGI_FORMAT_B8G8R8A8_UNORM) {
                return;
            }
            const std::size_t rowBytes = static_cast<std::size_t>(width) * 4u;
            const std::size_t totalBytes = rowBytes * height;
            if (totalBytes > kMaxFrameBytes || pitch < rowBytes) {
                return;
            }
            try {
                cachedFrame.resize(totalBytes);
            } catch (...) {
                return;
            }
            if (pitch == rowBytes) {
                std::memcpy(cachedFrame.data(), src, totalBytes);
            } else {
                const auto* srcBytes = static_cast<const std::uint8_t*>(src);
                for (UINT y = 0; y < height; ++y) {
                    std::memcpy(cachedFrame.data() + static_cast<std::size_t>(y) * rowBytes,
                                srcBytes + static_cast<std::size_t>(y) * pitch, rowBytes);
                }
            }
            cachedWidth = width;
            cachedHeight = height;
            cachedFormat = format;
        };

        HANDLE waitHandles[2] = {availableEvent_, stopEvent_};
        while (true) {
            if (WaitForSingleObject(stopEvent_, 0) == WAIT_OBJECT_0) {
                break;
            }
#if IDDCX_VERSION_MINOR >= 6
            if (inSysMem) {
                IDDCX_METADATA meta{};
                meta.Size = IDD_STRUCTURE_SIZE(IDDCX_METADATA);
                IDDCX_SYSTEM_BUFFER_INFO sysInfo{};
                sysInfo.Size = IDD_STRUCTURE_SIZE(IDDCX_SYSTEM_BUFFER_INFO);
                IDARG_OUT_RELEASEANDACQUIRESYSTEMBUFFER out{};
                out.pMetaData = &meta;
                out.pBufferInfo = &sysInfo;
                const HRESULT hr = IddCxSwapChainReleaseAndAcquireSystemBuffer(swapChain_, &out);
                if (hr == E_PENDING) {
                    const DWORD waited = WaitForMultipleObjects(2, waitHandles, FALSE, 25);
                    if (waited == WAIT_OBJECT_0 + 1) {
                        break;
                    }
                    if (waited == WAIT_TIMEOUT) {
                        publisher.markActive(true, true);
                        if (!cachedFrame.empty() && publisher.needsInitialFrame()) {
                            const DirtyBand full{0u, cachedHeight, static_cast<std::uint64_t>(cachedWidth) * cachedHeight, true};
                            if (publisher.publish(cachedFrame.data(), cachedWidth, cachedHeight, cachedWidth * 4u,
                                                  cachedFormat, true, full)) {
                                std::vector<std::uint8_t>().swap(cachedFrame);
                            }
                        }
                    }
                    continue;
                }
                if (FAILED(hr)) {
                    break;
                }
                const auto dirty = queryDirtyBand(meta.DirtyRectCount, sysInfo.Width, sysInfo.Height);
                if (publisher.publish(sysInfo.pBuffer, sysInfo.Width, sysInfo.Height, sysInfo.Pitch,
                                      sysInfo.Format, true, dirty)) {
                    if (!cachedFrame.empty()) {
                        std::vector<std::uint8_t>().swap(cachedFrame);
                    }
                } else {
                    cacheFrameOnce(sysInfo.pBuffer, sysInfo.Width, sysInfo.Height, sysInfo.Pitch, sysInfo.Format);
                }
                (void)IddCxSwapChainFinishedProcessingFrame(swapChain_);
                continue;
            }
#endif
            // Non-system-memory swapchain (hardware GPU or IddCx 1.4-1.5 such as Win10 1903/1909)
            // cannot serve zero-copy SHM; drain frames so DXGI handles capture while keeping
            // driverActive=1 so custom resolution control remains available.
            IDARG_OUT_RELEASEANDACQUIREBUFFER out{};
            const HRESULT hr = IddCxSwapChainReleaseAndAcquireBuffer(swapChain_, &out);
            if (hr == E_PENDING) {
                const DWORD waited = WaitForMultipleObjects(2, waitHandles, FALSE, 25);
                if (waited == WAIT_OBJECT_0 + 1) {
                    break;
                }
                if (waited == WAIT_TIMEOUT) {
                    publisher.markActive(true, false);
                }
                continue;
            }
            if (FAILED(hr)) {
                break;
            }
            publisher.markActive(true, false);
            (void)IddCxSwapChainFinishedProcessingFrame(swapChain_);
        }
        publisher.markActive(false, inSysMem != FALSE);
    }

    IDDCX_SWAPCHAIN swapChain_ = nullptr;
    HANDLE availableEvent_ = nullptr;
    HANDLE stopEvent_ = nullptr;
    LUID adapterLuid_{};
    std::array<RECT, 64> rectScratch_{};
    std::array<DirtyRect, 64> dirtyScratch_{};
    std::thread thread_;
};

struct DeviceContext {
    WDFDEVICE device = nullptr;
    IDDCX_ADAPTER adapter = nullptr;
    std::mutex monitorMutex;
    IDDCX_MONITOR monitor = nullptr;
    bool ready = false;
    std::size_t leases = 0;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DeviceContext, getDeviceContext)

// WDF zeroes this context for every open, including opens by Windows itself.
// Only an explicit acquire on a writable handle may attach a monitor.
struct FileContext {
    bool acquired;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(FileContext, getFileContext)

struct AdapterContext {
    DeviceContext* deviceCtx = nullptr;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(AdapterContext, getAdapterContext)

struct MonitorContext {
    std::unique_ptr<SwapChainProcessor> processor;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(MonitorContext, getMonitorContext)

NTSTATUS EvtMonitorAssignSwapChain(IDDCX_MONITOR monitor, const IDARG_IN_SETSWAPCHAIN* inArgs) noexcept {
    try {
        auto* ctx = getMonitorContext(monitor);
        ctx->processor.reset();
        ctx->processor = std::make_unique<SwapChainProcessor>(inArgs->hSwapChain, inArgs->hNextSurfaceAvailable, inArgs->RenderAdapterLuid);
        return STATUS_SUCCESS;
    } catch (...) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
}

NTSTATUS EvtMonitorUnassignSwapChain(IDDCX_MONITOR monitor) noexcept {
    auto* ctx = getMonitorContext(monitor);
    ctx->processor.reset();
    return STATUS_SUCCESS;
}

NTSTATUS EvtMonitorGetDefaultDescriptionModes(IDDCX_MONITOR, const IDARG_IN_GETDEFAULTDESCRIPTIONMODES* inArgs, IDARG_OUT_GETDEFAULTDESCRIPTIONMODES* outArgs) noexcept {
    try {
        const auto modes = collectActiveModes();
        outArgs->DefaultMonitorModeBufferOutputCount = static_cast<UINT>(modes.size());
        outArgs->PreferredMonitorModeIdx = 0;
        if (inArgs->DefaultMonitorModeBufferInputCount == 0) {
            return STATUS_SUCCESS;
        }
        if (inArgs->DefaultMonitorModeBufferInputCount < modes.size()) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        for (std::size_t i = 0; i < modes.size(); ++i) {
            inArgs->pDefaultMonitorModes[i] = createMonitorMode(modes[i].width, modes[i].height, modes[i].vSync);
        }
        return STATUS_SUCCESS;
    } catch (...) {
        return STATUS_UNSUCCESSFUL;
    }
}

NTSTATUS EvtMonitorQueryTargetModes(IDDCX_MONITOR, const IDARG_IN_QUERYTARGETMODES* inArgs, IDARG_OUT_QUERYTARGETMODES* outArgs) noexcept {
    try {
        const auto modes = collectActiveModes();
        outArgs->TargetModeBufferOutputCount = static_cast<UINT>(modes.size());
        if (inArgs->TargetModeBufferInputCount == 0) {
            return STATUS_SUCCESS;
        }
        if (inArgs->TargetModeBufferInputCount < modes.size()) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        for (std::size_t i = 0; i < modes.size(); ++i) {
            inArgs->pTargetModes[i] = createTargetMode(modes[i].width, modes[i].height, modes[i].vSync);
        }
        return STATUS_SUCCESS;
    } catch (...) {
        return STATUS_UNSUCCESSFUL;
    }
}

NTSTATUS EvtParseMonitorDescription(const IDARG_IN_PARSEMONITORDESCRIPTION* inArgs, IDARG_OUT_PARSEMONITORDESCRIPTION* outArgs) noexcept {
    try {
        const auto modes = collectActiveModes();
        outArgs->MonitorModeBufferOutputCount = static_cast<UINT>(modes.size());
        outArgs->PreferredMonitorModeIdx = 0;
        if (inArgs->MonitorModeBufferInputCount == 0) {
            return STATUS_SUCCESS;
        }
        if (inArgs->MonitorModeBufferInputCount < modes.size()) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        for (std::size_t i = 0; i < modes.size(); ++i) {
            inArgs->pMonitorModes[i] = createMonitorMode(modes[i].width, modes[i].height, modes[i].vSync);
        }
        return STATUS_SUCCESS;
    } catch (...) {
        return STATUS_UNSUCCESSFUL;
    }
}

NTSTATUS EvtAdapterCommitModes(IDDCX_ADAPTER, const IDARG_IN_COMMITMODES*) noexcept {
    return STATUS_SUCCESS;
}

void EvtMonitorContextCleanup(WDFOBJECT object) noexcept {
    auto* ctx = getMonitorContext(object);
    ctx->~MonitorContext();
}

NTSTATUS createAndArriveMonitor(DeviceContext* devCtx) noexcept {
    constexpr GUID kVirtualMonitorContainerId = {
        0x8a5b3c1du, 0x4e2fu, 0x4a9bu, {0x9cu, 0x7du, 0x2eu, 0x1fu, 0x6au, 0x8bu, 0x3cu, 0x4du}};
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, MonitorContext);
    attr.EvtCleanupCallback = EvtMonitorContextCleanup;

    IDDCX_MONITOR_INFO info{};
    info.Size = IDD_STRUCTURE_SIZE(IDDCX_MONITOR_INFO);
    info.MonitorType = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI;
    info.ConnectorIndex = 0;
    info.MonitorDescription.Size = IDD_STRUCTURE_SIZE(IDDCX_MONITOR_DESCRIPTION);
    info.MonitorDescription.Type = IDDCX_MONITOR_DESCRIPTION_TYPE_EDID;
    info.MonitorDescription.DataSize = 0;
    info.MonitorDescription.pData = nullptr;
    info.MonitorContainerId = kVirtualMonitorContainerId;

    IDARG_IN_MONITORCREATE createIn{};
    createIn.ObjectAttributes = &attr;
    createIn.pMonitorInfo = &info;
    IDARG_OUT_MONITORCREATE createOut{};
    NTSTATUS status = IddCxMonitorCreate(devCtx->adapter, &createIn, &createOut);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    devCtx->monitor = createOut.MonitorObject;
    auto* monCtx = getMonitorContext(devCtx->monitor);
    new (monCtx) MonitorContext();

    IDARG_OUT_MONITORARRIVAL arrivalOut{};
    status = IddCxMonitorArrival(devCtx->monitor, &arrivalOut);
    if (!NT_SUCCESS(status)) {
        WdfObjectDelete(devCtx->monitor);
        devCtx->monitor = nullptr;
    }
    return status;
}

NTSTATUS departMonitor(DeviceContext* ctx) noexcept {
    if (!ctx->monitor) {
        return STATUS_SUCCESS;
    }
    const auto status = IddCxMonitorDeparture(ctx->monitor);
    if (NT_SUCCESS(status)) {
        // IddCx destroys the monitor on departure.
        ctx->monitor = nullptr;
    }
    return status;
}

NTSTATUS controlMonitor(DeviceContext* ctx, WDFREQUEST request, size_t inputSize, ULONG code) {
    const auto file = WdfRequestGetFileObject(request);
    if (!file) {
        return STATUS_INVALID_HANDLE;
    }
    auto* client = getFileContext(file);
    std::lock_guard lock(ctx->monitorMutex);
    if (!ctx->ready) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (code == kAcquireMonitor && !inputSize) {
        if (!ctx->monitor) {
            const auto status = createAndArriveMonitor(ctx);
            if (!NT_SUCCESS(status)) {
                return status;
            }
        }
        if (!client->acquired) {
            client->acquired = true;
            ++ctx->leases;
        }
        return STATUS_SUCCESS;
    }
    if (!client->acquired) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (code == kCheckLastLease && !inputSize) {
        return ctx->leases == 1 ? STATUS_SUCCESS : STATUS_DEVICE_BUSY;
    }
    if (code != kSetCustomMode || inputSize != sizeof(CustomMode)) {
        return STATUS_INVALID_PARAMETER;
    }
    void* input = nullptr;
    auto status = WdfRequestRetrieveInputBuffer(request, sizeof(CustomMode), &input, nullptr);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    const auto mode = *static_cast<const CustomMode*>(input);
    if (!isValidCustomMode(mode.width, mode.height)) {
        return STATUS_INVALID_PARAMETER;
    }
    status = departMonitor(ctx);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    DisplayModeSpec previous;
    {
        std::lock_guard modeLock(gCustomModeMutex);
        previous = gCustomMode;
        gCustomMode = {mode.width, mode.height, 60};
    }
    status = createAndArriveMonitor(ctx);
    if (!NT_SUCCESS(status)) {
        {
            std::lock_guard modeLock(gCustomModeMutex);
            gCustomMode = previous;
        }
        (void)createAndArriveMonitor(ctx);
    }
    return status;
}

void EvtDeviceIoControl(WDFDEVICE device, WDFREQUEST request, size_t outputSize, size_t inputSize, ULONG code) noexcept {
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    if (!outputSize && (code == kAcquireMonitor || code == kCheckLastLease || code == kSetCustomMode)) {
        try {
            status = controlMonitor(getDeviceContext(device), request, inputSize, code);
        } catch (...) {
            status = STATUS_UNSUCCESSFUL;
        }
    }
    WdfRequestComplete(request, status);
}

// File close runs after all requests on this file have retired, even when
// the owner was killed between submitting an acquire and reading its result.
void EvtFileClose(WDFFILEOBJECT file) noexcept {
    if (!getFileContext(file)->acquired) {
        return;
    }
    auto* ctx = getDeviceContext(WdfFileObjectGetDevice(file));
    try {
        std::lock_guard lock(ctx->monitorMutex);
        if (--ctx->leases != 0) {
            return;
        }
        if (!NT_SUCCESS(departMonitor(ctx))) {
            WdfDeviceSetFailed(ctx->device, WdfDeviceFailedAttemptRestart);
            return;
        }
        std::lock_guard modeLock(gCustomModeMutex);
        gCustomMode = {};
    } catch (...) {
        WdfDeviceSetFailed(ctx->device, WdfDeviceFailedAttemptRestart);
    }
}

void EvtDeviceContextCleanup(WDFOBJECT object) noexcept {
    getDeviceContext(object)->~DeviceContext();
}

NTSTATUS EvtAdapterInitFinished(IDDCX_ADAPTER adapter, const IDARG_IN_ADAPTER_INIT_FINISHED* inArgs) noexcept {
    if (NT_SUCCESS(inArgs->AdapterInitStatus)) {
        auto* ctx = getAdapterContext(adapter)->deviceCtx;
        try {
            std::lock_guard lock(ctx->monitorMutex);
            ctx->ready = true;
        } catch (...) {
            return STATUS_UNSUCCESSFUL;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS EvtDeviceD0Entry(WDFDEVICE device, WDF_POWER_DEVICE_STATE) noexcept {
    auto* ctx = getDeviceContext(device);
    if (ctx->adapter) {
        return STATUS_SUCCESS;
    }
    static IDDCX_ENDPOINT_VERSION fwVer = [] {
        IDDCX_ENDPOINT_VERSION v{};
        v.Size = IDD_STRUCTURE_SIZE(IDDCX_ENDPOINT_VERSION);
        v.MajorVer = 1;
        return v;
    }();
    static IDDCX_ENDPOINT_VERSION hwVer = [] {
        IDDCX_ENDPOINT_VERSION v{};
        v.Size = IDD_STRUCTURE_SIZE(IDDCX_ENDPOINT_VERSION);
        v.MajorVer = 1;
        return v;
    }();

    IDDCX_ADAPTER_CAPS caps{};
    caps.Size = IDD_STRUCTURE_SIZE(IDDCX_ADAPTER_CAPS);
    caps.MaxMonitorsSupported = 1;
    caps.EndPointDiagnostics.Size = IDD_STRUCTURE_SIZE(IDDCX_ENDPOINT_DIAGNOSTIC_INFO);
    caps.EndPointDiagnostics.GammaSupport = IDDCX_FEATURE_IMPLEMENTATION_NONE;
    caps.EndPointDiagnostics.TransmissionType = IDDCX_TRANSMISSION_TYPE_WIRED_OTHER;
    caps.EndPointDiagnostics.pEndPointFriendlyName = kAdapterFriendlyName;
    caps.EndPointDiagnostics.pEndPointManufacturerName = L"Ultraterimal";
    caps.EndPointDiagnostics.pEndPointModelName = L"Virtual Display";
    caps.EndPointDiagnostics.pFirmwareVersion = &fwVer;
    caps.EndPointDiagnostics.pHardwareVersion = &hwVer;
    caps.Flags = IDDCX_ADAPTER_FLAGS_USE_SMALLEST_MODE;

    WDF_OBJECT_ATTRIBUTES adapterAttr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&adapterAttr, AdapterContext);

    IDARG_IN_ADAPTER_INIT init{};
    init.WdfDevice = device;
    init.pCaps = &caps;
    init.ObjectAttributes = &adapterAttr;
    IDARG_OUT_ADAPTER_INIT out{};
    NTSTATUS status = IddCxAdapterInitAsync(&init, &out);
    if (NT_SUCCESS(status)) {
        ctx->adapter = out.AdapterObject;
        getAdapterContext(ctx->adapter)->deviceCtx = ctx;
    }
    return status;
}

NTSTATUS EvtDriverDeviceAdd(WDFDRIVER, PWDFDEVICE_INIT deviceInit) noexcept {
    WDF_PNPPOWER_EVENT_CALLBACKS pnp{};
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDeviceD0Entry = EvtDeviceD0Entry;
    WdfDeviceInitSetPnpPowerEventCallbacks(deviceInit, &pnp);

    IDD_CX_CLIENT_CONFIG config;
    IDD_CX_CLIENT_CONFIG_INIT(&config);
    config.EvtIddCxDeviceIoControl = EvtDeviceIoControl;
    config.EvtIddCxAdapterInitFinished = EvtAdapterInitFinished;
    config.EvtIddCxParseMonitorDescription = EvtParseMonitorDescription;
    config.EvtIddCxMonitorGetDefaultDescriptionModes = EvtMonitorGetDefaultDescriptionModes;
    config.EvtIddCxMonitorQueryTargetModes = EvtMonitorQueryTargetModes;
    config.EvtIddCxAdapterCommitModes = EvtAdapterCommitModes;
    config.EvtIddCxMonitorAssignSwapChain = EvtMonitorAssignSwapChain;
    config.EvtIddCxMonitorUnassignSwapChain = EvtMonitorUnassignSwapChain;

    NTSTATUS status = IddCxDeviceInitConfig(deviceInit, &config);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    WDF_FILEOBJECT_CONFIG files;
    WDF_FILEOBJECT_CONFIG_INIT(&files, WDF_NO_EVENT_CALLBACK, EvtFileClose, WDF_NO_EVENT_CALLBACK);
    WDF_OBJECT_ATTRIBUTES fileAttr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&fileAttr, FileContext);
    fileAttr.SynchronizationScope = WdfSynchronizationScopeNone;
    fileAttr.ExecutionLevel = WdfExecutionLevelPassive;
    WdfDeviceInitSetFileObjectConfig(deviceInit, &files, &fileAttr);

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, DeviceContext);
    attr.EvtCleanupCallback = EvtDeviceContextCleanup;
    WDFDEVICE device = nullptr;
    status = WdfDeviceCreate(&deviceInit, &attr, &device);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    auto* ctx = getDeviceContext(device);
    new (ctx) DeviceContext();
    ctx->device = device;
    status = IddCxDeviceInitialize(device);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    return WdfDeviceCreateDeviceInterface(device, &kControlInterface, nullptr);
}

} // namespace

extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT driverObject, PUNICODE_STRING registryPath) noexcept {
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, EvtDriverDeviceAdd);
    return WdfDriverCreate(driverObject, registryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
