#include "wire_policy.transport.h"

#include <algorithm>

namespace ultraterimal::agent {
NativeWirePolicy::Entry* NativeWirePolicy::findLocked(std::string_view key) {
    for (auto& entry : entries_) {
        if (entry.key == key) {
            return &entry;
        }
    }
    return nullptr;
}

NativeWirePolicy::Entry& NativeWirePolicy::entryLocked(std::string_view key, Clock::time_point now) {
    if (auto* existing = findLocked(key)) {
        existing->lastUsed = now;
        return *existing;
    }
    if (entries_.size() >= kMaxEndpoints) {
        auto oldest = std::min_element(entries_.begin(), entries_.end(), [](const Entry& left, const Entry& right) {
            return left.lastUsed < right.lastUsed;
        });
        entries_.erase(oldest);
    }
    entries_.push_back(Entry{.key = std::string(key), .lastUsed = now});
    return entries_.back();
}

NativeWireDecision NativeWirePolicy::select(std::string_view key, std::chrono::seconds connectTimeout, Clock::time_point now) {
    const auto budget = std::clamp(std::chrono::duration_cast<std::chrono::milliseconds>(connectTimeout) / 4, kMinQuicTimeout, kMaxQuicTimeout);
    std::lock_guard lock(mutex_);
    auto& entry = entryLocked(key, now);
    if (!entry.preferTls) {
        return {.tryQuic = true, .probeTrial = false, .quicTimeout = budget};
    }
    if (!entry.probeInFlight && now >= entry.cooldownUntil) {
        entry.probeInFlight = true;
        return {.tryQuic = true, .probeTrial = true, .quicTimeout = std::min(budget, kProbeQuicTimeout)};
    }
    return {.tryQuic = false, .probeTrial = false, .quicTimeout = budget};
}

void NativeWirePolicy::onQuicHandshakeFailed(std::string_view key, Clock::time_point now) {
    std::lock_guard lock(mutex_);
    auto& entry = entryLocked(key, now);
    if (entry.preferTls) {
        entry.cooldown = std::min(entry.cooldown * 2, kMaxCooldown);
    } else {
        entry.preferTls = true;
        entry.cooldown = kInitialCooldown;
    }
    entry.probeInFlight = false;
    entry.earlyStalls = 0;
    entry.cooldownUntil = now + entry.cooldown;
}

void NativeWirePolicy::onQuicHandshakeSucceeded(std::string_view key, Clock::time_point now) {
    std::lock_guard lock(mutex_);
    (void)entryLocked(key, now);
}

void NativeWirePolicy::onQuicProbeCancelled(std::string_view key, Clock::time_point now) {
    std::lock_guard lock(mutex_);
    if (auto* entry = findLocked(key)) {
        entry->lastUsed = now;
        entry->probeInFlight = false;
    }
}

void NativeWirePolicy::onQuicSessionEnded(std::string_view key, Clock::duration aliveDuration, std::uint64_t payloadBytes, bool orderlyClose, Clock::time_point now) {
    const bool healthy = orderlyClose || aliveDuration >= kHealthyAliveDuration || payloadBytes >= kHealthyPayloadBytes;
    const bool earlyStall = !healthy && aliveDuration < kEarlyStallDuration && payloadBytes < kEarlyStallBytes;
    std::lock_guard lock(mutex_);
    auto& entry = entryLocked(key, now);
    if (healthy) {
        entry.preferTls = false;
        entry.probeInFlight = false;
        entry.earlyStalls = 0;
        entry.cooldown = kInitialCooldown;
        entry.cooldownUntil = {};
        return;
    }
    if (earlyStall) {
        if (entry.preferTls) {
            entry.probeInFlight = false;
            entry.cooldown = std::min(entry.cooldown * 2, kMaxCooldown);
            entry.cooldownUntil = now + entry.cooldown;
            entry.earlyStalls = 0;
        } else if (++entry.earlyStalls >= kEarlyStallThreshold) {
            entry.preferTls = true;
            entry.probeInFlight = false;
            entry.earlyStalls = 0;
            entry.cooldown = kInitialCooldown;
            entry.cooldownUntil = now + entry.cooldown;
        }
        return;
    }
    entry.earlyStalls = 0;
    if (entry.preferTls) {
        entry.probeInFlight = false;
        entry.cooldownUntil = now + entry.cooldown;
    }
}

void NativeWirePolicy::onTlsConnectFailed(std::string_view key, Clock::time_point now) {
    std::lock_guard lock(mutex_);
    auto& entry = entryLocked(key, now);
    entry.preferTls = false;
    entry.probeInFlight = false;
    entry.earlyStalls = 0;
    entry.cooldown = kInitialCooldown;
    entry.cooldownUntil = {};
}

std::string nativeEndpointKey(const ConnectionConfig& config) {
    std::string key;
    key.reserve(config.host.size() + config.address.size() + config.port.size() + 2);
    key.append(config.host);
    key.push_back('|');
    key.append(config.address);
    key.push_back('|');
    key.append(config.port);
    return key;
}

NativeWirePolicy& globalNativeWirePolicy() {
    static NativeWirePolicy policy;
    return policy;
}
} // namespace ultraterimal::agent
