#include "idd_topology.transport.h"

#include <algorithm>
#include <array>
#include <cwctype>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <windows.h>

#include <dxgi1_2.h>
#include <sddl.h>
#include <wrl/client.h>

#include "handle.types.h"
#include "idd/idd_shared.protocol.h"

namespace ultraterimal::agent {
namespace {

struct SavedTopology {
    std::mutex mutex;
    bool valid = false;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
};

SavedTopology& savedTopology() {
    static SavedTopology instance;
    return instance;
}

constexpr UINT32 kLeaseMagic = 0x5554544Cu; // "UTTL"
constexpr std::size_t kMaxLeaseSlots = 8;
constexpr std::size_t kMaxSavedPaths = 8;
constexpr std::size_t kMaxSavedModes = 16;

struct SharedLeaseTable {
    std::uint32_t magic;
    std::array<std::uint32_t, kMaxLeaseSlots> pids;
    std::uint32_t savedValid;
    std::uint32_t savedPathCount;
    std::uint32_t savedModeCount;
    std::array<DISPLAYCONFIG_PATH_INFO, kMaxSavedPaths> savedPaths;
    std::array<DISPLAYCONFIG_MODE_INFO, kMaxSavedModes> savedModes;
};

bool isProcessAlive(DWORD pid) noexcept {
    if (pid == 0) {
        return false;
    }
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
    if (!process) {
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    const DWORD wait = WaitForSingleObject(process, 0);
    CloseHandle(process);
    return wait == WAIT_TIMEOUT;
}

HANDLE createNamedMutexWithFallback(const wchar_t* globalName, const wchar_t* localName) noexcept {
    UniqueLocalMem<void> sd;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = FALSE;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)", SDDL_REVISION_1, sd.put(), nullptr)) {
        sa.lpSecurityDescriptor = sd.get();
    }
    HANDLE handle = CreateMutexW(sa.lpSecurityDescriptor ? &sa : nullptr, FALSE, globalName);
    if (!handle && GetLastError() == ERROR_ACCESS_DENIED) {
        handle = CreateMutexW(nullptr, FALSE, localName);
    }
    return handle;
}

HANDLE createNamedMappingWithFallback(const wchar_t* globalName, const wchar_t* localName, DWORD size) noexcept {
    UniqueLocalMem<void> sd;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = FALSE;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)", SDDL_REVISION_1, sd.put(), nullptr)) {
        sa.lpSecurityDescriptor = sd.get();
    }
    HANDLE handle = CreateFileMappingW(INVALID_HANDLE_VALUE, sa.lpSecurityDescriptor ? &sa : nullptr, PAGE_READWRITE, 0, size, globalName);
    if (!handle && GetLastError() == ERROR_ACCESS_DENIED) {
        handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, size, localName);
    }
    return handle;
}

struct PersistentSnapshotMapping {
    std::mutex mutex;
    UniqueHandle handle;
};

PersistentSnapshotMapping& persistentSnapshotMapping() {
    static PersistentSnapshotMapping instance;
    return instance;
}

bool sameLuid(const LUID& a, const LUID& b) noexcept {
    return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}

class ScopedSharedTopologyTable {
  public:
    explicit ScopedSharedTopologyTable(DWORD timeoutMs = 1000) noexcept {
        lock_ = createNamedMutexWithFallback(L"Global\\UltraterimalDesktopTopologyLock", L"Local\\UltraterimalDesktopTopologyLock");
        mapping_ = createNamedMappingWithFallback(L"Global\\UltraterimalDesktopTopologyState", L"Local\\UltraterimalDesktopTopologyState", static_cast<DWORD>(sizeof(SharedLeaseTable)));
        if (!lock_ || !mapping_) {
            return;
        }
        const DWORD wait = WaitForSingleObject(lock_, timeoutMs);
        if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) {
            return;
        }
        locked_ = true;
        table_ = static_cast<SharedLeaseTable*>(MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedLeaseTable)));
        if (table_ && table_->magic != kLeaseMagic) {
            table_->magic = kLeaseMagic;
            table_->pids.fill(0);
            table_->savedValid = 0;
            table_->savedPathCount = 0;
            table_->savedModeCount = 0;
        }
    }
    ~ScopedSharedTopologyTable() {
        if (table_) {
            UnmapViewOfFile(table_);
        }
        if (locked_) {
            ReleaseMutex(lock_);
        }
        if (mapping_) {
            CloseHandle(mapping_);
        }
        if (lock_) {
            CloseHandle(lock_);
        }
    }
    ScopedSharedTopologyTable(const ScopedSharedTopologyTable&) = delete;
    ScopedSharedTopologyTable& operator=(const ScopedSharedTopologyTable&) = delete;

    bool locked() const noexcept { return locked_ && table_ != nullptr; }
    SharedLeaseTable* table() const noexcept { return table_; }
    HANDLE duplicateMapping() const noexcept {
        if (!mapping_) {
            return nullptr;
        }
        HANDLE dup = nullptr;
        if (!DuplicateHandle(GetCurrentProcess(), mapping_, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
            return nullptr;
        }
        return dup;
    }

  private:
    HANDLE lock_ = nullptr;
    HANDLE mapping_ = nullptr;
    bool locked_ = false;
    SharedLeaseTable* table_ = nullptr;
};

void saveSharedTopologySnapshot(const std::vector<DISPLAYCONFIG_PATH_INFO>& paths,
                                const std::vector<DISPLAYCONFIG_MODE_INFO>& modes) noexcept {
    if (paths.empty() || paths.size() > kMaxSavedPaths || modes.size() > kMaxSavedModes) {
        return;
    }
    ScopedSharedTopologyTable shared(1000);
    if (!shared.locked()) {
        return;
    }
    auto* table = shared.table();
    if (!table->savedValid) {
        table->savedPathCount = static_cast<std::uint32_t>(paths.size());
        table->savedModeCount = static_cast<std::uint32_t>(modes.size());
        std::copy(paths.begin(), paths.end(), table->savedPaths.begin());
        std::copy(modes.begin(), modes.end(), table->savedModes.begin());
        table->savedValid = 1;
        // Keep a mapping reference open so the pagefile section stays alive across process handoffs.
        auto& persistent = persistentSnapshotMapping();
        std::lock_guard lock(persistent.mutex);
        if (!persistent.handle) {
            persistent.handle.reset(shared.duplicateMapping());
        }
    }
}

bool takeSharedTopologySnapshot(std::vector<DISPLAYCONFIG_PATH_INFO>& paths,
                                std::vector<DISPLAYCONFIG_MODE_INFO>& modes) noexcept {
    ScopedSharedTopologyTable shared(1000);
    if (!shared.locked()) {
        return false;
    }
    auto* table = shared.table();
    bool found = false;
    if (table->savedValid && table->savedPathCount > 0 && table->savedPathCount <= kMaxSavedPaths &&
        table->savedModeCount <= kMaxSavedModes) {
        try {
            paths.assign(table->savedPaths.begin(), table->savedPaths.begin() + table->savedPathCount);
            modes.assign(table->savedModes.begin(), table->savedModes.begin() + table->savedModeCount);
            found = true;
        } catch (...) {
            found = false;
        }
        table->savedValid = 0;
        table->savedPathCount = 0;
        table->savedModeCount = 0;
    }
    {
        auto& persistent = persistentSnapshotMapping();
        std::lock_guard lock(persistent.mutex);
        persistent.handle.reset();
    }
    return found;
}

void clearSharedTopologySnapshot() noexcept {
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    (void)takeSharedTopologySnapshot(paths, modes);
}

void snapshotCurrentActiveTopologyIfNeeded() noexcept {
    UINT32 pathCount = 0;
    UINT32 modeCount = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS || pathCount == 0) {
        return;
    }
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) != ERROR_SUCCESS) {
        return;
    }
    paths.resize(pathCount);
    modes.resize(modeCount);
    saveSharedTopologySnapshot(paths, modes);
    auto& saved = savedTopology();
    std::lock_guard lock(saved.mutex);
    if (!saved.valid) {
        saved.paths = std::move(paths);
        saved.modes = std::move(modes);
        saved.valid = true;
    }
}

void clearSavedTopology() noexcept {
    clearSharedTopologySnapshot();
    auto& saved = savedTopology();
    std::lock_guard lock(saved.mutex);
    saved.valid = false;
    saved.paths.clear();
    saved.modes.clear();
}

using Microsoft::WRL::ComPtr;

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
        if (deviceString.empty() || isUltraterimalIddAdapter(deviceString)) {
            return false;
        }
        return !isSoftwareDisplayAdapter(deviceString, 0);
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

bool ensureIddPrimaryIfSoftwareDisplay(std::uint32_t requestedWidth, std::uint32_t requestedHeight) noexcept {
    try {
        UINT32 pathCount = 0;
        UINT32 modeCount = 0;
        if (GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS || pathCount == 0) {
            return false;
        }
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
        if (QueryDisplayConfig(QDC_ALL_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) != ERROR_SUCCESS) {
            return false;
        }
        paths.resize(pathCount);
        modes.resize(modeCount);

        bool hasHardwareActive = false;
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
                if (!iddCandidate || isActive) {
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
                        hasHardwareActive = true;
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

        if (!iddCandidate || hasHardwareActive) {
            return false;
        }
        const bool hasRequestedMode = idd::isValidCustomMode(requestedWidth, requestedHeight);
        if (iddAlreadyActive && activePathCount == 1 &&
            (!hasRequestedMode || (iddActiveWidth == requestedWidth && iddActiveHeight == requestedHeight))) {
            return true;
        }

        const bool hadNonIddActive = activePathCount > (iddAlreadyActive ? 1u : 0u);
        if (hadNonIddActive) {
            snapshotCurrentActiveTopologyIfNeeded();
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
        if (status == ERROR_SUCCESS) {
            Sleep(120);
            return true;
        }
        return false;
    } catch (...) {
        return false;
    }
}

bool restoreDisplayTopologyAfterIdd() noexcept {
    try {
        UINT32 pathCount = 0;
        UINT32 modeCount = 0;
        if (GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS || pathCount == 0) {
            return false;
        }
        std::vector<DISPLAYCONFIG_PATH_INFO> allPaths(pathCount);
        std::vector<DISPLAYCONFIG_MODE_INFO> allModes(modeCount);
        if (QueryDisplayConfig(QDC_ALL_PATHS, &pathCount, allPaths.data(), &modeCount, allModes.data(), nullptr) != ERROR_SUCCESS) {
            return false;
        }
        allPaths.resize(pathCount);
        allModes.resize(modeCount);

        bool iddActive = false;
        bool hasHardwareActive = false;
        DisplayAdapterClassifier classifier;
        for (const auto& path : allPaths) {
            if ((path.flags & DISPLAYCONFIG_PATH_ACTIVE) == 0) {
                continue;
            }
            if (classifier.pathIsIdd(path)) {
                iddActive = true;
                continue;
            }
            const auto gdiName = queryDisplaySourceGdiName(path.sourceInfo.adapterId, path.sourceInfo.id);
            if (classifier.isHardwareGpu(path.sourceInfo.adapterId, gdiName)) {
                hasHardwareActive = true;
            }
        }
        if (!iddActive || hasHardwareActive) {
            clearSavedTopology();
            return false;
        }

        {
            std::vector<DISPLAYCONFIG_PATH_INFO> restorePaths;
            std::vector<DISPLAYCONFIG_MODE_INFO> restoreModes;
            if (!takeSharedTopologySnapshot(restorePaths, restoreModes)) {
                auto& saved = savedTopology();
                std::lock_guard lock(saved.mutex);
                if (saved.valid && !saved.paths.empty()) {
                    restorePaths = std::move(saved.paths);
                    restoreModes = std::move(saved.modes);
                }
                saved.valid = false;
                saved.paths.clear();
                saved.modes.clear();
            } else {
                auto& saved = savedTopology();
                std::lock_guard lock(saved.mutex);
                saved.valid = false;
                saved.paths.clear();
                saved.modes.clear();
            }
            if (!restorePaths.empty()) {
                bool savedHasNonIdd = false;
                for (const auto& path : restorePaths) {
                    if (!classifier.pathIsIdd(path)) {
                        savedHasNonIdd = true;
                        break;
                    }
                }
                if (savedHasNonIdd) {
                    const LONG status = SetDisplayConfig(
                        static_cast<UINT32>(restorePaths.size()),
                        restorePaths.data(),
                        static_cast<UINT32>(restoreModes.size()),
                        restoreModes.data(),
                        SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES | SDC_SAVE_TO_DATABASE);
                    if (status == ERROR_SUCCESS) {
                        Sleep(120);
                        return true;
                    }
                }
            }
        }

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

        for (const auto& path : allPaths) {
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
        if (chosen.empty()) {
            return false;
        }

        LONG status = SetDisplayConfig(
            static_cast<UINT32>(chosen.size()),
            chosen.data(),
            0,
            nullptr,
            SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES | SDC_SAVE_TO_DATABASE);
        if (status != ERROR_SUCCESS && chosen.size() > 1) {
            status = SetDisplayConfig(
                1,
                chosen.data(),
                0,
                nullptr,
                SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES | SDC_SAVE_TO_DATABASE);
        }
        if (status == ERROR_SUCCESS) {
            Sleep(120);
            return true;
        }
        return false;
    } catch (...) {
        return false;
    }
}

DesktopDisplayTopologyLease::DesktopDisplayTopologyLease() noexcept : pid_(GetCurrentProcessId()) {
    ScopedSharedTopologyTable shared(2000);
    if (!shared.locked()) {
        return;
    }
    auto* table = shared.table();
    bool present = false;
    for (auto& slot : table->pids) {
        if (slot == pid_) {
            present = true;
        } else if (slot != 0 && !isProcessAlive(slot)) {
            slot = 0;
        }
    }
    if (!present) {
        for (auto& slot : table->pids) {
            if (slot == 0) {
                slot = pid_;
                present = true;
                break;
            }
        }
    }
    acquired_ = present;
    if (acquired_) {
        // Keep the named section pinned for the lifetime of this worker lease.
        mapping_ = shared.duplicateMapping();
    }
}

DesktopDisplayTopologyLease::~DesktopDisplayTopologyLease() {
    if (!acquired_) {
        if (mapping_) {
            CloseHandle(static_cast<HANDLE>(mapping_));
            mapping_ = nullptr;
        }
        return;
    }
    bool shouldRestore = false;
    {
        ScopedSharedTopologyTable shared(2000);
        if (shared.locked()) {
            auto* table = shared.table();
            std::size_t liveCount = 0;
            for (auto& slot : table->pids) {
                if (slot == pid_ || (slot != 0 && !isProcessAlive(slot))) {
                    slot = 0;
                } else if (slot != 0) {
                    ++liveCount;
                }
            }
            shouldRestore = (liveCount == 0);
        }
    }
    if (shouldRestore) {
        (void)restoreDisplayTopologyAfterIdd();
    }
    if (mapping_) {
        CloseHandle(static_cast<HANDLE>(mapping_));
        mapping_ = nullptr;
    }
}

} // namespace ultraterimal::agent
