#pragma once
#include <cstdint>

#include "ultraterimal/protocol/message.protocol.h"

namespace ultraterimal::protocol {
inline constexpr std::uint32_t kDesktopSessionVersion = 1;
inline constexpr std::uint64_t kDesktopAudio = 2;
inline constexpr std::uint64_t kDesktopCustomResolution = 4;
inline constexpr std::uint64_t kDesktopTextInput = 8;
inline bool validDesktopSessionCapabilities(const wire::DesktopSessionCapabilities& offer) {
    return offer.minimum_version() > 0 && offer.minimum_version() <= offer.maximum_version() && offer.maximum_version() <= 65535;
}
inline wire::DesktopSessionCapabilities desktopSessionCapabilities(bool desktopAudio = false, bool customResolution = false, bool textInput = false) {
    wire::DesktopSessionCapabilities offer;
    offer.set_minimum_version(kDesktopSessionVersion);
    offer.set_maximum_version(kDesktopSessionVersion);
    offer.set_features((desktopAudio ? kDesktopAudio : 0) | (customResolution ? kDesktopCustomResolution : 0) | (textInput ? kDesktopTextInput : 0));
    return offer;
}
} // namespace ultraterimal::protocol
