#include "idd_topology.transport.h"

#include <algorithm>
#include <array>
#include <cfgmgr32.h>
#include <chrono>
#include <cwctype>
#include <string>
#include <utility>
#include <vector>

#include <windows.h>

#include <dxgi1_2.h>
#include <sddl.h>
#include <wrl/client.h>

#include "idd/idd_control.protocol.h"
#include "idd/idd_shared.protocol.h"

namespace ultraterimal::agent {
namespace {

using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

struct DisplayTopology {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;

    bool query(UINT32 flags) {
        for (int attempt = 0; attempt < 3; ++attempt) {
            UINT32 pathCount = 0;
            UINT32 modeCount = 0;
            if (GetDisplayConfigBufferSizes(flags, &pathCount, &modeCount) != ERROR_SUCCESS) {
                return false;
            }
            paths.resize(pathCount);
            modes.resize(modeCount);
            if (!pathCount) {
                return true;
            }
            const auto status = QueryDisplayConfig(flags, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
            if (status == ERROR_INSUFFICIENT_BUFFER) {
                continue; // A monitor arrived between the two calls.
            }
            if (status != ERROR_SUCCESS) {
                return false;
            }
            paths.resize(pathCount);
            modes.resize(modeCount);
            return true;
        }
        return false;
    }
};

// Serialize snapshot, arrival, mode changes and final restoration. File
// lifetime in the driver, not this lock or a PID table, owns the monitor.
class TopologyLock {
  public:
    TopologyLock() noexcept {
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)", SDDL_REVISION_1, descriptor_.put(), nullptr)) {
            return;
        }
        security_.lpSecurityDescriptor = descriptor_.get();
        mutex_.reset(CreateMutexW(&security_, FALSE, L"Global\\UltraterimalDesktopTopologyLock"));
        if (mutex_) {
            const DWORD wait = WaitForSingleObject(mutex_.get(), 3000);
            locked_ = wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED;
        }
    }
    ~TopologyLock() {
        if (locked_) {
            ReleaseMutex(mutex_.get());
        }
    }
    explicit operator bool() const noexcept { return locked_; }
    SECURITY_ATTRIBUTES* security() noexcept { return &security_; }

  private:
    SECURITY_ATTRIBUTES security_{sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE};
    UniqueLocalMem<void> descriptor_;
    UniqueHandle mutex_;
    bool locked_ = false;
};

struct SavedTopology {
    UINT32 pathCount;
    UINT32 modeCount;
    std::array<DISPLAYCONFIG_PATH_INFO, 8> paths;
    std::array<DISPLAYCONFIG_MODE_INFO, 16> modes;
};

UniqueHandle shareSnapshot(TopologyLock& lock, const DisplayTopology& active, bool iddActive) noexcept {
    UniqueHandle mapping(CreateFileMappingW(INVALID_HANDLE_VALUE, lock.security(), PAGE_READWRITE, 0, sizeof(SavedTopology),
                                            L"Global\\UltraterimalDesktopTopologySnapshot"));
    if (!mapping || GetLastError() == ERROR_ALREADY_EXISTS || iddActive || active.paths.empty()) {
        return mapping;
    }
    auto* saved = static_cast<SavedTopology*>(MapViewOfFile(mapping.get(), FILE_MAP_WRITE, 0, 0, sizeof(SavedTopology)));
    if (saved) {
        if (active.paths.size() <= saved->paths.size() && active.modes.size() <= saved->modes.size()) {
            std::ranges::copy(active.paths, saved->paths.begin());
            std::ranges::copy(active.modes, saved->modes.begin());
            saved->modeCount = static_cast<UINT32>(active.modes.size());
            saved->pathCount = static_cast<UINT32>(active.paths.size());
        }
        UnmapViewOfFile(saved);
    }
    return mapping;
}

UniqueHandle openIddControl() {
    auto interfaceId = idd::kControlInterface;
    ULONG length = 0;
    if (CM_Get_Device_Interface_List_SizeW(&length, &interfaceId, nullptr, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || length < 2) {
        return UniqueHandle{};
    }
    std::vector<wchar_t> paths(length);
    if (CM_Get_Device_Interface_ListW(&interfaceId, nullptr, paths.data(), length, CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || !paths.front()) {
        return UniqueHandle{};
    }
    return UniqueHandle(CreateFileW(paths.data(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
}

bool controlMonitor(HANDLE device, DWORD code, idd::CustomMode* mode = nullptr) noexcept {
    UniqueHandle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event) {
        return false;
    }
    OVERLAPPED operation{};
    operation.hEvent = event.get();
    DWORD bytes = 0;
    if (DeviceIoControl(device, code, mode, mode ? static_cast<DWORD>(sizeof(*mode)) : 0, nullptr, 0, &bytes, &operation)) {
        return true;
    }
    if (GetLastError() != ERROR_IO_PENDING) {
        return false;
    }
    if (WaitForSingleObject(event.get(), 2500) != WAIT_OBJECT_0) {
        CancelIoEx(device, &operation);
        (void)GetOverlappedResult(device, &operation, &bytes, TRUE);
        return false;
    }
    return GetOverlappedResult(device, &operation, &bytes, FALSE) != FALSE;
}

bool sameLuid(const LUID& a, const LUID& b) noexcept {
    return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}

bool containsIgnoreCase(std::wstring_view haystack, std::wstring_view needle) noexcept {
    if (needle.empty() || needle.size() > haystack.size()) {
        return false;
    }
    const auto it = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
                                [](wchar_t a, wchar_t b) { return std::towlower(a) == std::towlower(b); });
    return it != haystack.end();
}

std::wstring queryDisplayAdapterName(const LUID& adapterId) {
    DISPLAYCONFIG_ADAPTER_NAME name{};
    name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME;
    name.header.size = sizeof(name);
    name.header.adapterId = adapterId;
    if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS) {
        return {};
    }
    return name.adapterDevicePath;
}

std::wstring queryDisplaySourceGdiName(const LUID& adapterId, std::uint32_t sourceId) {
    DISPLAYCONFIG_SOURCE_DEVICE_NAME name{};
    name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
    name.header.size = sizeof(name);
    name.header.adapterId = adapterId;
    name.header.id = sourceId;
    if (DisplayConfigGetDeviceInfo(&name.header) != ERROR_SUCCESS) {
        return {};
    }
    return name.viewGdiDeviceName;
}

std::wstring queryDisplayDeviceString(std::wstring_view gdiDeviceName) {
    if (gdiDeviceName.empty()) {
        return {};
    }
    DISPLAY_DEVICEW device{};
    device.cb = sizeof(device);
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &device, 0); ++i) {
        if (gdiDeviceName == device.DeviceName) {
            return device.DeviceString;
        }
        device.cb = sizeof(device);
    }
    return {};
}

class DisplayAdapterClassifier {
  public:
    DisplayAdapterClassifier() {
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory_))) && factory_) {
            for (UINT i = 0;; ++i) {
                ComPtr<IDXGIAdapter1> adapter;
                if (factory_->EnumAdapters1(i, &adapter) != S_OK) {
                    break;
                }
                DXGI_ADAPTER_DESC1 desc{};
                if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                    const bool isIdd = isUltraterimalIddAdapter(desc.Description);
                    const bool isHw = !isIdd && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 &&
                                      !isSoftwareDisplayAdapter(desc.Description, desc.VendorId);
                    adapters_.push_back({desc.AdapterLuid, isIdd, isHw});
                }
            }
        }
    }

    bool isHardwareGpu(const LUID& adapterId, std::wstring_view gdiDeviceName) const {
        for (const auto& entry : adapters_) {
            if (sameLuid(entry.luid, adapterId)) {
                return entry.isHardware;
            }
        }
        const auto deviceString = queryDisplayDeviceString(gdiDeviceName);
        // An unidentified active output is not evidence of a software GPU.
        return !isUltraterimalIddAdapter(deviceString) && !isSoftwareDisplayAdapter(deviceString, 0);
    }

    bool pathIsIdd(const DISPLAYCONFIG_PATH_INFO& path) {
        const auto luid = path.sourceInfo.adapterId;
        for (const auto& entry : adapters_) {
            if (sameLuid(entry.luid, luid) && entry.isIdd) {
                return true;
            }
        }
        for (const auto& cached : iddLuidCache_) {
            if (sameLuid(cached.first, luid)) {
                return cached.second;
            }
        }
        const auto gdiName = queryDisplaySourceGdiName(luid, path.sourceInfo.id);
        const bool isIdd = (!gdiName.empty() && isDisplayUltraterimalIdd(gdiName)) ||
                           containsIgnoreCase(queryDisplayAdapterName(luid), L"ultraterimalidd");
        iddLuidCache_.push_back({luid, isIdd});
        return isIdd;
    }

  private:
    struct AdapterEntry {
        LUID luid{};
        bool isIdd = false;
        bool isHardware = false;
    };
    ComPtr<IDXGIFactory1> factory_;
    std::vector<AdapterEntry> adapters_;
    std::vector<std::pair<LUID, bool>> iddLuidCache_;
};

} // namespace

bool isUltraterimalIddAdapter(std::wstring_view description) noexcept {
    return containsIgnoreCase(description, idd::kAdapterFriendlyName) ||
           containsIgnoreCase(description, L"UltraterimalIdd");
}

bool isSoftwareDisplayAdapter(std::wstring_view description, std::uint32_t vendorId) noexcept {
    if (isUltraterimalIddAdapter(description)) {
        return false;
    }
    // Known software, virtual, and server BMC/IPMI VGA PCI vendor IDs:
    // 0x1414 Microsoft (Basic Display / WARP / Hyper-V)
    // 0x1AF4 Red Hat VirtIO
    // 0x1B36 Red Hat QEMU/QXL
    // 0x1234 QEMU/Bochs stdvga
    // 0x15AD VMware
    // 0x80EE VirtualBox
    // 0x1AB8 Parallels
    // 0x19E5 Huawei Hi1710/Hi1711 iBMC VGA
    // 0x1A03 ASPEED AST BMC VGA
    // 0x126F Silicon Motion BMC VGA
    if (vendorId == 0x1414u || vendorId == 0x1AF4u || vendorId == 0x1B36u ||
        vendorId == 0x1234u || vendorId == 0x15ADu || vendorId == 0x80EEu ||
        vendorId == 0x1AB8u || vendorId == 0x19E5u || vendorId == 0x1A03u ||
        vendorId == 0x126Fu) {
        return true;
    }
    constexpr std::array<std::wstring_view, 15> kSoftwareKeywords = {
        L"Microsoft Basic Display",
        L"Microsoft Basic Render",
        L"Microsoft Hyper-V Video",
        L"Microsoft Remote Display",
        L"VirtIO",
        L"QXL",
        L"Bochs",
        L"Standard VGA",
        L"VMware SVGA",
        L"VirtualBox",
        L"Parallels",
        L"SiliconMotion",
        L"Silicon Motion",
        L"ASPEED",
        L"Matrox G200e",
    };
    for (const auto keyword : kSoftwareKeywords) {
        if (containsIgnoreCase(description, keyword)) {
            return true;
        }
    }
    return false;
}

bool isDisplayUltraterimalIdd(std::wstring_view displayDeviceName) noexcept {
    const auto deviceString = queryDisplayDeviceString(displayDeviceName);
    return isUltraterimalIddAdapter(deviceString);
}

namespace {
ActiveDisplays classifyActive(const DisplayTopology& topology) {
    DisplayAdapterClassifier classifier;
    ActiveDisplays active;
    for (const auto& path : topology.paths) {
        if (classifier.pathIsIdd(path)) {
            active.idd = true;
        } else if (classifier.isHardwareGpu(path.sourceInfo.adapterId, queryDisplaySourceGdiName(path.sourceInfo.adapterId, path.sourceInfo.id))) {
            active.hardware = true;
        } else {
            active.software = true;
        }
    }
    return active;
}

bool selectIddPrimary(UINT32 requestedWidth = 0, UINT32 requestedHeight = 0) {
    // Arrival completes before the Windows display configuration and DXGI
    // necessarily expose the target. Never select a disconnected stale path.
    const auto deadline = Clock::now() + std::chrono::seconds(2);
    const bool hasRequestedMode = idd::isValidCustomMode(requestedWidth, requestedHeight);
    bool applied = false;
    DisplayTopology topology;
    do {
        if (!topology.query(QDC_ALL_PATHS)) {
            return false;
        }
        const auto& paths = topology.paths;
        const auto& modes = topology.modes;
        DisplayAdapterClassifier classifier;
        std::size_t activePathCount = 0;
        const DISPLAYCONFIG_PATH_INFO* iddCandidate = nullptr;
        bool iddAlreadyActive = false;
        UINT32 iddActiveWidth = 0;
        UINT32 iddActiveHeight = 0;
        UINT32 preferredWidth = 1920;
        UINT32 preferredHeight = 1080;

        for (const auto& path : paths) {
            const bool isActive = (path.flags & DISPLAYCONFIG_PATH_ACTIVE) != 0;
            const bool isIdd = classifier.pathIsIdd(path);
            if (isIdd) {
                if (path.targetInfo.targetAvailable && (!iddCandidate || isActive)) {
                    iddCandidate = &path;
                }
                if (isActive) {
                    iddAlreadyActive = true;
                    if (path.sourceInfo.modeInfoIdx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID &&
                        path.sourceInfo.modeInfoIdx < modes.size() &&
                        modes[path.sourceInfo.modeInfoIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
                        const auto& src = modes[path.sourceInfo.modeInfoIdx].sourceMode;
                        if (src.width >= idd::kMinCustomWidth && src.width <= idd::kMaxWidth &&
                            src.height >= idd::kMinCustomHeight && src.height <= idd::kMaxHeight) {
                            iddActiveWidth = src.width;
                            iddActiveHeight = src.height;
                        }
                    }
                }
            }
            if (isActive) {
                ++activePathCount;
                if (!isIdd) {
                    const auto gdiName = queryDisplaySourceGdiName(path.sourceInfo.adapterId, path.sourceInfo.id);
                    if (classifier.isHardwareGpu(path.sourceInfo.adapterId, gdiName)) {
                        return false;
                    }
                    if (path.sourceInfo.modeInfoIdx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID &&
                        path.sourceInfo.modeInfoIdx < modes.size() &&
                        modes[path.sourceInfo.modeInfoIdx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
                        const auto& src = modes[path.sourceInfo.modeInfoIdx].sourceMode;
                        if (src.width >= 1024 && src.width <= 3840 && src.height >= 720 && src.height <= 2160) {
                            preferredWidth = std::max(preferredWidth, src.width);
                            preferredHeight = std::max(preferredHeight, src.height);
                        }
                    }
                }
            }
        }

        if (iddCandidate && iddAlreadyActive && activePathCount == 1 &&
            (applied || !hasRequestedMode || (iddActiveWidth == requestedWidth && iddActiveHeight == requestedHeight))) {
            return true;
        }
        if (!iddCandidate || applied) {
            Sleep(40);
            continue;
        }

        const UINT32 fallbackWidth = iddActiveWidth ? iddActiveWidth : preferredWidth;
        const UINT32 fallbackHeight = iddActiveHeight ? iddActiveHeight : preferredHeight;
        const UINT32 targetWidth = hasRequestedMode ? requestedWidth : fallbackWidth;
        const UINT32 targetHeight = hasRequestedMode ? requestedHeight : fallbackHeight;

        auto applyIddMode = [&](UINT32 w, UINT32 h) -> LONG {
            DISPLAYCONFIG_PATH_INFO newPath{};
            newPath.sourceInfo.adapterId = iddCandidate->sourceInfo.adapterId;
            newPath.sourceInfo.id = iddCandidate->sourceInfo.id;
            newPath.sourceInfo.modeInfoIdx = 0;
            newPath.targetInfo.adapterId = iddCandidate->targetInfo.adapterId;
            newPath.targetInfo.id = iddCandidate->targetInfo.id;
            newPath.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
            newPath.targetInfo.outputTechnology = iddCandidate->targetInfo.outputTechnology;
            newPath.targetInfo.rotation = DISPLAYCONFIG_ROTATION_IDENTITY;
            newPath.targetInfo.scaling = DISPLAYCONFIG_SCALING_PREFERRED;
            newPath.targetInfo.refreshRate.Numerator = 60;
            newPath.targetInfo.refreshRate.Denominator = 1;
            newPath.targetInfo.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
            newPath.flags = DISPLAYCONFIG_PATH_ACTIVE;

            DISPLAYCONFIG_MODE_INFO newSourceMode{};
            newSourceMode.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
            newSourceMode.id = newPath.sourceInfo.id;
            newSourceMode.adapterId = newPath.sourceInfo.adapterId;
            newSourceMode.sourceMode.width = w;
            newSourceMode.sourceMode.height = h;
            newSourceMode.sourceMode.pixelFormat = DISPLAYCONFIG_PIXELFORMAT_32BPP;
            newSourceMode.sourceMode.position.x = 0;
            newSourceMode.sourceMode.position.y = 0;

            // Intentionally omit SDC_SAVE_TO_DATABASE so temporary IDD hijacking is
            // not persisted as the permanent OS display topology.
            LONG status = SetDisplayConfig(
                1, &newPath, 1, &newSourceMode,
                SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES);
            if (status != ERROR_SUCCESS) {
                newPath.targetInfo.scaling = DISPLAYCONFIG_SCALING{};
                newPath.targetInfo.refreshRate.Numerator = 0;
                newPath.targetInfo.refreshRate.Denominator = 0;
                newPath.targetInfo.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_UNSPECIFIED;
                status = SetDisplayConfig(
                    1, &newPath, 1, &newSourceMode,
                    SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES);
            }
            return status;
        };

        LONG status = applyIddMode(targetWidth, targetHeight);
        if (status != ERROR_SUCCESS && hasRequestedMode &&
            (fallbackWidth != targetWidth || fallbackHeight != targetHeight)) {
            status = applyIddMode(fallbackWidth, fallbackHeight);
        }
        applied = status == ERROR_SUCCESS;
        Sleep(40);
    } while (Clock::now() < deadline);
    return false;
}

void restoreDisplayTopology(HANDLE snapshot) noexcept {
    try {
        DisplayTopology topology;
        if (!topology.query(QDC_ONLY_ACTIVE_PATHS)) {
            return;
        }
        const auto active = classifyActive(topology);
        if (!active.idd || active.hardware) {
            return;
        }
        if (snapshot) {
            auto* saved = static_cast<SavedTopology*>(MapViewOfFile(snapshot, FILE_MAP_COPY, 0, 0, sizeof(SavedTopology)));
            if (saved) {
                const bool restored = saved->pathCount && saved->pathCount <= saved->paths.size() && saved->modeCount <= saved->modes.size() &&
                                      SetDisplayConfig(saved->pathCount, saved->paths.data(), saved->modeCount, saved->modes.data(),
                                                       SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES) == ERROR_SUCCESS;
                UnmapViewOfFile(saved);
                if (restored) {
                    return;
                }
            }
        }
        if (!topology.query(QDC_ALL_PATHS)) {
            return;
        }
        DisplayAdapterClassifier classifier;
        std::vector<DISPLAYCONFIG_PATH_INFO> hardwareCandidates;
        std::vector<DISPLAYCONFIG_PATH_INFO> fallbackCandidates;
        const auto addUnique = [](std::vector<DISPLAYCONFIG_PATH_INFO>& dest, const DISPLAYCONFIG_PATH_INFO& candidate) {
            for (const auto& existing : dest) {
                if (sameLuid(existing.sourceInfo.adapterId, candidate.sourceInfo.adapterId) &&
                    existing.sourceInfo.id == candidate.sourceInfo.id) {
                    return;
                }
                if (sameLuid(existing.targetInfo.adapterId, candidate.targetInfo.adapterId) &&
                    existing.targetInfo.id == candidate.targetInfo.id) {
                    return;
                }
            }
            DISPLAYCONFIG_PATH_INFO cleaned = candidate;
            cleaned.sourceInfo.cloneGroupId = DISPLAYCONFIG_PATH_CLONE_GROUP_INVALID;
            cleaned.sourceInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
            cleaned.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
            cleaned.flags = DISPLAYCONFIG_PATH_ACTIVE;
            dest.push_back(cleaned);
        };

        for (const auto& path : topology.paths) {
            if (!path.targetInfo.targetAvailable || classifier.pathIsIdd(path)) {
                continue;
            }
            const auto gdiName = queryDisplaySourceGdiName(path.sourceInfo.adapterId, path.sourceInfo.id);
            if (classifier.isHardwareGpu(path.sourceInfo.adapterId, gdiName)) {
                addUnique(hardwareCandidates, path);
            } else {
                addUnique(fallbackCandidates, path);
            }
        }

        auto& chosen = !hardwareCandidates.empty() ? hardwareCandidates : fallbackCandidates;
        if (!chosen.empty()) {
            constexpr UINT32 flags = SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES;
            if (SetDisplayConfig(static_cast<UINT32>(chosen.size()), chosen.data(), 0, nullptr, flags) != ERROR_SUCCESS && chosen.size() > 1) {
                (void)SetDisplayConfig(1, chosen.data(), 0, nullptr, flags);
            }
        }
    } catch (...) {
        // The driver's file close still unplugs the monitor.
    }
}
} // namespace

bool DesktopDisplayTopologyLease::prepare(bool preferIdd) noexcept {
    TopologyLock lock;
    if (!lock) {
        return false;
    }
    try {
        DisplayTopology topology;
        if (!topology.query(QDC_ONLY_ACTIVE_PATHS)) {
            return false;
        }
        const auto active = classifyActive(topology);
        if (!active.needsIdd(preferIdd)) {
            releaseLocked();
            return false;
        }
        if (!device_) {
            auto device = openIddControl();
            if (!device) {
                return false;
            }
            // The first arrival can change the active paths immediately.
            snapshot_ = shareSnapshot(lock, topology, active.idd);
            device_ = std::move(device);
        }
        if (controlMonitor(device_.get(), idd::kAcquireMonitor) && selectIddPrimary()) {
            return true;
        }
    } catch (...) {
        // Capture may still be possible on an existing software output.
    }
    releaseLocked();
    return false;
}

bool DesktopDisplayTopologyLease::requestCustomMode(std::uint32_t width, std::uint32_t height) noexcept {
    if (!device_ || !idd::isValidCustomMode(width, height)) {
        return false;
    }
    TopologyLock lock;
    idd::CustomMode mode{width, height};
    try {
        return lock && controlMonitor(device_.get(), idd::kSetCustomMode, &mode) && selectIddPrimary(width, height);
    } catch (...) {
        return false;
    }
}

void DesktopDisplayTopologyLease::releaseLocked() noexcept {
    if (device_ && controlMonitor(device_.get(), idd::kCheckLastLease)) {
        restoreDisplayTopology(snapshot_.get());
    }
    device_.reset();
    snapshot_.reset();
}

DesktopDisplayTopologyLease::~DesktopDisplayTopologyLease() {
    if (device_) {
        TopologyLock lock;
        if (lock) {
            releaseLocked();
        }
    }
}

} // namespace ultraterimal::agent
