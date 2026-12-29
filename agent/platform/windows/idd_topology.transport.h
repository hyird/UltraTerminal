#pragma once

#include <cstdint>
#include <string_view>

#include "handle.types.h"

namespace ultraterimal::agent {

// Returns true when an adapter description belongs to Ultraterimal's IDD driver.
bool isUltraterimalIddAdapter(std::wstring_view description) noexcept;

// Returns true for software / paravirtual display adapters (VirtIO-GPU DOD,
// Microsoft Basic Display, Hyper-V Video, QXL, Bochs/QEMU, etc.) that lack
// hardware acceleration and suffer from slow WARP DXGI readback.
bool isSoftwareDisplayAdapter(std::wstring_view description, std::uint32_t vendorId = 0) noexcept;

// Returns true when the given GDI display name (e.g. L"\\\\.\\DISPLAY1") is
// backed by Ultraterimal Virtual Display.
bool isDisplayUltraterimalIdd(std::wstring_view displayDeviceName) noexcept;

struct ActiveDisplays {
    bool hardware = false;
    bool software = false;
    bool idd = false;

    // A one-shot tool can share an existing IDD, but should not replace a
    // usable VM console just to take a screenshot or resolve input geometry.
    bool needsIdd(bool preferIdd) const noexcept {
        return !hardware && (idd || preferIdd || !software);
    }
};

// One lease per desktop operation, not per DXGI capture. Keep it across
// capture resets, desktop changes and resize requests.
class DesktopDisplayTopologyLease {
  public:
    DesktopDisplayTopologyLease() noexcept = default;
    ~DesktopDisplayTopologyLease();

    DesktopDisplayTopologyLease(const DesktopDisplayTopologyLease&) = delete;
    DesktopDisplayTopologyLease& operator=(const DesktopDisplayTopologyLease&) = delete;

    bool prepare(bool preferIdd) noexcept;
    bool connected() const noexcept { return static_cast<bool>(device_); }
    bool requestCustomMode(std::uint32_t width, std::uint32_t height) noexcept;

  private:
    void releaseLocked() noexcept;

    UniqueHandle device_;
    UniqueHandle snapshot_;
};

} // namespace ultraterimal::agent
