#pragma once

#include <cstdint>
#include <devioctl.h>

#include <windows.h>

namespace ultraterimal::agent::idd {

inline constexpr GUID kControlInterface = {
    0xd5554b49, 0xee6c, 0x47d6, {0x9d, 0x2d, 0x05, 0x80, 0xdb, 0x80, 0xa6, 0x06}};

// Acquisition is idempotent per file object. Closing the last acquired file
// unplugs the monitor, including when Windows terminates a desktop worker.
inline constexpr DWORD kAcquireMonitor = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_WRITE_ACCESS);
inline constexpr DWORD kCheckLastLease = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_WRITE_ACCESS);
inline constexpr DWORD kSetCustomMode = CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_WRITE_ACCESS);

struct CustomMode {
    std::uint32_t width;
    std::uint32_t height;
};

} // namespace ultraterimal::agent::idd
