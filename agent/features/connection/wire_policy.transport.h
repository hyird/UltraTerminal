#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>

#include "connection.config.h"

namespace ultraterimal::agent {
struct NativeWireDecision {
    bool tryQuic = true;
    bool probeTrial = false;
    std::chrono::milliseconds quicTimeout{2500};
};

// Thread-safe per-endpoint transport health memory modeled after auto-wire
// path probing: skips broken UDP paths during cooldown while periodically
// probing QUIC recovery without delaying interactive reconnects.
class NativeWirePolicy {
  public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::size_t kMaxEndpoints = 16;
    static constexpr auto kMinQuicTimeout = std::chrono::milliseconds(1000);
    static constexpr auto kMaxQuicTimeout = std::chrono::milliseconds(2500);
    static constexpr auto kProbeQuicTimeout = std::chrono::milliseconds(1500);
    static constexpr auto kInitialCooldown = std::chrono::seconds(30);
    static constexpr auto kMaxCooldown = std::chrono::seconds(240);
    static constexpr auto kEarlyStallDuration = std::chrono::seconds(15);
    static constexpr std::uint64_t kEarlyStallBytes = 64 * 1024;
    static constexpr auto kHealthyAliveDuration = std::chrono::seconds(20);
    static constexpr std::uint64_t kHealthyPayloadBytes = 64 * 1024;
    static constexpr unsigned kEarlyStallThreshold = 2;

    NativeWireDecision select(std::string_view key, std::chrono::seconds connectTimeout, Clock::time_point now = Clock::now());
    void onQuicHandshakeFailed(std::string_view key, Clock::time_point now = Clock::now());
    void onQuicHandshakeSucceeded(std::string_view key, Clock::time_point now = Clock::now());
    void onQuicProbeCancelled(std::string_view key, Clock::time_point now = Clock::now());
    void onQuicSessionEnded(std::string_view key, Clock::duration aliveDuration, std::uint64_t payloadBytes, bool orderlyClose, Clock::time_point now = Clock::now());
    void onTlsConnectFailed(std::string_view key, Clock::time_point now = Clock::now());

  private:
    struct Entry {
        std::string key;
        bool preferTls = false;
        bool probeInFlight = false;
        unsigned earlyStalls = 0;
        std::chrono::seconds cooldown{kInitialCooldown};
        Clock::time_point cooldownUntil{};
        Clock::time_point lastUsed{};
    };

    Entry& entryLocked(std::string_view key, Clock::time_point now);
    Entry* findLocked(std::string_view key);

    std::mutex mutex_;
    std::deque<Entry> entries_;
};

std::string nativeEndpointKey(const ConnectionConfig& config);
NativeWirePolicy& globalNativeWirePolicy();
} // namespace ultraterimal::agent
