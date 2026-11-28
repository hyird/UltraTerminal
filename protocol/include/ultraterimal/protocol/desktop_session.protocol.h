#pragma once
#include <cstdint>

#include "ultraterimal/protocol/message.protocol.h"

namespace ultraterimal::protocol {
inline constexpr std::uint32_t kDesktopSessionVersion = 1;
inline constexpr std::uint64_t kDesktopInputFreshness = 1;
inline constexpr std::uint64_t kDesktopAudio = 2;
inline constexpr std::uint64_t kDesktopCustomResolution = 4;
struct DesktopSessionAgreement {
    std::uint32_t version = 0;
    std::uint64_t features = 0;
    bool operator==(const DesktopSessionAgreement&) const = default;
};
inline bool validDesktopSessionCapabilities(const wire::DesktopSessionCapabilities& offer) {
    return offer.minimum_version() > 0 && offer.minimum_version() <= offer.maximum_version() && offer.maximum_version() <= 65535;
}
inline wire::DesktopSessionCapabilities desktopSessionCapabilities(bool desktopAudio = false, bool customResolution = false) {
    wire::DesktopSessionCapabilities offer;
    offer.set_minimum_version(kDesktopSessionVersion);
    offer.set_maximum_version(kDesktopSessionVersion);
    offer.set_features(kDesktopInputFreshness | (desktopAudio ? kDesktopAudio : 0) | (customResolution ? kDesktopCustomResolution : 0));
    return offer;
}
inline DesktopSessionAgreement negotiateDesktopSession(const wire::DesktopSessionCapabilities& peer, bool desktopAudio = false) {
    if (!validDesktopSessionCapabilities(peer) || peer.minimum_version() > kDesktopSessionVersion || peer.maximum_version() < kDesktopSessionVersion) {
        return {};
    }
    const std::uint64_t supported = kDesktopInputFreshness | (desktopAudio ? kDesktopAudio : 0);
    return {kDesktopSessionVersion, peer.features() & supported};
}
} // namespace ultraterimal::protocol
