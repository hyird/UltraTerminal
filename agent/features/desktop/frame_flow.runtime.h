#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <iterator>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>

namespace ultraterimal::agent {
// Owner-loop receiver credit. Encoded dependent frames are never discarded.
// Frame ACKs release credit; RTT probes and byte-saturated ACK delivery estimate
// path capacity. Unsaturated offered load is not a capacity ceiling.
class DesktopFrameFlow {
  public:
    using Clock = std::chrono::steady_clock;
    enum class FrameType { kVideo,
                           kKeyFrame,
                           kRepeatedVideo,
                           kRepeatedKeyFrame };
    struct Rate {
        std::uint32_t framesPerSecond = 30;
        std::uint32_t bitrate = kTargetVideoBitrate;
    };
    static constexpr std::size_t kMaximumInFlightFrames = 128;
    // Clarity budget, encode/decode cost, receiver credit and congestion still
    // decide the actual cadence below this ceiling.
    static constexpr std::uint32_t kMinimumFramesPerSecond = 5, kMaximumFramesPerSecond = 60;
    static constexpr std::uint32_t kMinimumVideoBitrate = 64000, kMaximumVideoBitrate = 100000000;
    static constexpr std::uint32_t kTargetVideoBitrate = 16000000;
    static constexpr std::uint32_t kDefaultMaximumInFlightFrames = 16;
    // Public-internet recommended target bitrate by resolution:
    // <=720p: 8 Mbps, 1080p: 16 Mbps, 1440p: 24 Mbps, 4K: 32 Mbps.
    static std::uint32_t targetBitrateForGeometry(std::uint32_t width, std::uint32_t height) noexcept {
        const std::uint64_t pixels = static_cast<std::uint64_t>(width) * height;
        constexpr std::uint64_t k720p = 1280ull * 720ull;
        constexpr std::uint64_t k1080p = 1920ull * 1080ull;
        constexpr std::uint64_t k1440p = 2560ull * 1440ull;
        constexpr std::uint64_t k2160p = 3840ull * 2160ull;
        if (pixels <= k720p) {
            return 8000000u;
        }
        if (pixels <= k1080p) {
            return static_cast<std::uint32_t>(8000000ull + (pixels - k720p) * 8000000ull / (k1080p - k720p));
        }
        if (pixels <= k1440p) {
            return static_cast<std::uint32_t>(16000000ull + (pixels - k1080p) * 8000000ull / (k1440p - k1080p));
        }
        const auto clamped = std::min(pixels, k2160p);
        return static_cast<std::uint32_t>(24000000ull + (clamped - k1440p) * 8000000ull / (k2160p - k1440p));
    }
    std::uint32_t targetBitrate() const noexcept { return targetBitrateForGeometry(width_, height_); }
    Rate rate() const { return rate_; }
    bool background() const { return background_; }
    std::pair<std::uint32_t, std::uint32_t> geometry() const { return {width_, height_}; }
    bool setGeometry(std::uint32_t width, std::uint32_t height) {
        if (width < 16 || height < 16 || width > 4096 || height > 4096 || (width & 1) || (height & 1) || static_cast<std::uint64_t>(width) * height > 4096ull * 2160) {
            return false;
        }
        const auto previousTarget = targetBitrate();
        width_ = width;
        height_ = height;
        const auto nextTarget = targetBitrate();
        if (rate_.bitrate > nextTarget || (!congestionSamples_ && !congestionCeiling_ && rate_.bitrate == previousTarget)) {
            rate_.bitrate = nextTarget;
        }
        if (congestionCeiling_ && *congestionCeiling_ > nextTarget) {
            congestionCeiling_ = nextTarget;
        }
        videoFrameBytes_ = 0;
        videoPacingActive_ = false;
        partialMotion_ = false;
        updateFrameRate();
        return true;
    }
    void reset(std::uint64_t generation) {
        const bool preserveLink = generation_ != 0;
        generation_ = generation;
        pending_.clear();
        pendingBytes_ = 0;
        acknowledged_ = lastSent_ = 0;
        lastContentFrame_ = 0;
        lastAcknowledgedAt_ = {};
        baseline_.reset();
        if (!preserveLink) {
            unloadedTransit_.reset();
            deliveryBytesPerSecond_ = 0;
            lastCapacitySample_ = 0;
            lastCapacitySampleAt_ = {};
        }
        resetDeliveryWindow();
        backoffAfterFrame_ = 0;
        cleanProbeSeconds_ = 0;
        probingAboveCeiling_ = false;
        videoFrameBytes_ = 0;
        videoPacingActive_ = false;
        partialMotion_ = false;
        clientFrameLimit_ = kDefaultMaximumInFlightFrames;
        receiverFrameRate_ = kMaximumFramesPerSecond;
        decodeMicroseconds_ = 0;
        congestionSamples_ = 0;
        queueBacklogSamples_ = 0;
        consecutiveBackoffs_ = 0;
        narrowWindows_ = 0;
        healthySince_.reset();
    }
    void observeRoundTrip(std::chrono::microseconds elapsed, Clock::time_point now) {
        if (elapsed <= std::chrono::microseconds::zero() || elapsed >= std::chrono::seconds(60)) {
            return;
        }
        roundTrip_.observe(elapsed, now);
    }
    void observeFrame(FrameType type, std::size_t bytes, std::uint64_t changedPixels, std::chrono::microseconds elapsed) {
        if (keyFrame(type)) {
            return; // Codec startup and refresh bursts do not describe steady frame cost.
        }
        if (repeatedFrame(type)) {
            return; // Delivery aliases cannot erase the next changed picture's clarity/cost budget.
        }
        if (elapsed.count() > 0) {
            encodeMicroseconds_ = encodeMicroseconds_ ? (encodeMicroseconds_ * 7 + static_cast<std::uint64_t>(elapsed.count())) / 8 : static_cast<std::uint64_t>(elapsed.count());
        }
        const auto totalPixels = static_cast<std::uint64_t>(width_) * height_;
        const auto pixels = std::min(changedPixels, totalPixels);
        videoPacingActive_ = type == FrameType::kVideo && pixels != 0;
        if (videoPacingActive_) {
            partialMotion_ = totalPixels > 0 && pixels * 2 < totalPixels;
            const auto sample = std::min<std::uint64_t>(bytes, 4 * 1024 * 1024);
            // Track sudden large changed frames immediately so a quiet period of
            // 1KB updates cannot starve the first window-drag frame, then decay slowly.
            videoFrameBytes_ = !videoFrameBytes_ || sample > videoFrameBytes_
                                   ? sample
                                   : (videoFrameBytes_ * 15 + sample) / 16;
        }
        // Capacity and codec/receiver pressure still bound this increase.
        updateFrameRate(true, 4);
    }
    std::size_t frameWindow() const {
        if (!baseline_ && !roundTrip_) {
            return std::min<std::size_t>(2, clientFrameLimit_);
        }
        const auto frames = (static_cast<std::uint64_t>(pathDelay().count()) * rate_.framesPerSecond + 999999) / 1000000 + 16;
        return std::min<std::size_t>(std::clamp<std::uint64_t>(frames, 2, kMaximumInFlightFrames), clientFrameLimit_);
    }
    std::size_t byteWindow() const {
        const auto pacingBytesPerSecond = static_cast<std::uint64_t>(rate_.bitrate) / 8;
        const bool hasCongestionHistory = congestionSamples_ > 0 || congestionCeiling_.has_value();
        const auto delivery = (deliveryBytesPerSecond_ && (congestionSamples_ > 0 || (congestionCeiling_ && !probingAboveCeiling_)))
                                  ? std::min<std::uint64_t>(deliveryBytesPerSecond_, pacingBytesPerSecond)
                                  : pacingBytesPerSecond;
        const auto bytes = delivery * static_cast<std::uint64_t>(pathDelay().count() + 60000) / 1000000;
        // ACK delay and codec-size variation need a normal two-picture
        // cushion, just as frameWindow has slots beyond the path BDP.
        // Keyframes and repeats cannot inflate it; age/frame guards remain.
        const auto frameCushion = hasCongestionHistory
                                      ? std::min<std::uint64_t>(videoFrameBytes_ * 2, std::max<std::uint64_t>(bytes, delivery / 5))
                                      : videoFrameBytes_ * 2;
        const auto minWindow = hasCongestionHistory
                                   ? std::clamp<std::uint64_t>(delivery / 4, 16384, 65536)
                                   : 65536ull;
        return static_cast<std::size_t>(std::clamp<std::uint64_t>(std::max(bytes, frameCushion), minWindow, 4 * 1024 * 1024));
    }
    std::chrono::microseconds maximumFrameAge() const {
        const auto rtt = pathDelay();
        return std::max(rtt * 2, rtt + std::chrono::milliseconds(250));
    }
    bool canEncode(Clock::time_point now) const {
        return !background_ && (pending_.empty() || (pending_.size() < frameWindow() && pressureBytes(now) < byteWindow() && now - pending_.front().sent <= maximumFrameAge()));
    }
    std::size_t pendingBytes() const { return pendingBytes_; }
    std::size_t pendingFrames() const { return pending_.size(); }
    struct Snapshot {
        std::uint32_t frameWindow, byteWindow, pendingFrames, pendingBytes, pressureBytes, pathDelayMicroseconds, oldestFrameAgeMicroseconds, deliveryBytesPerSecond, blockingFlags;
    };
    Snapshot snapshot(Clock::time_point now) const {
        const auto age = pending_.empty() ? Clock::duration::zero() : std::max(now - pending_.front().sent, Clock::duration::zero());
        const auto bytes = pressureBytes(now);
        const auto flags = (background_ ? 1u : 0u) | (!pending_.empty() && pending_.size() >= frameWindow() ? 2u : 0u) |
                           (!pending_.empty() && bytes >= byteWindow() ? 4u : 0u) | (!pending_.empty() && age > maximumFrameAge() ? 8u : 0u);
        return {static_cast<std::uint32_t>(frameWindow()), static_cast<std::uint32_t>(byteWindow()), static_cast<std::uint32_t>(pending_.size()),
                static_cast<std::uint32_t>(pendingBytes_), static_cast<std::uint32_t>(bytes), static_cast<std::uint32_t>(pathDelay().count()),
                static_cast<std::uint32_t>(std::min<std::int64_t>(60000000, std::chrono::duration_cast<std::chrono::microseconds>(age).count())),
                static_cast<std::uint32_t>(deliveryBytesPerSecond_), flags};
    }
    std::size_t pressureBytes(Clock::time_point) const { return pendingBytes_; }
    void sent(std::uint64_t generation, std::uint64_t frame, Clock::time_point now, std::size_t bytes, FrameType type) {
        if (generation != generation_) {
            if (!generation || generation < generation_) {
                throw std::logic_error("Retired desktop generation sent");
            }
            reset(generation);
        }
        if (!frame || frame <= lastSent_ || pending_.size() >= kMaximumInFlightFrames || bytes > std::numeric_limits<std::size_t>::max() - pendingBytes_) {
            throw std::logic_error("Desktop frame exceeded receiver-credit safety bounds");
        }
        if (repeatedFrame(type) && !lastContentFrame_) {
            throw std::logic_error("Repeated desktop frame has no content baseline");
        }

        if (!repeatedFrame(type)) {
            lastContentFrame_ = frame;
        }
        pending_.push_back({frame, now, bytes, type});
        pendingBytes_ += bytes;
        lastSent_ = frame;
    }
    bool acknowledge(std::uint64_t generation, std::uint64_t frame, std::uint32_t decodeMicroseconds,
                     std::uint32_t queueDepth, Clock::time_point now, bool background = false, std::uint32_t advertisedMaximumPendingFrames = 0) {
        if (generation != generation_ || !frame || frame < acknowledged_ || advertisedMaximumPendingFrames > kMaximumInFlightFrames) {
            return false;
        }
        if (frame == acknowledged_) {
            setReceiver(background, advertisedMaximumPendingFrames);
            return true;
        }
        const auto found = std::find_if(pending_.begin(), pending_.end(), [frame](const Pending& value) { return value.frame == frame; });
        if (found == pending_.end() || now < found->sent) {
            return false;
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(now - found->sent);
        const bool decodedKeyFrame = keyFrame(found->type);
        const auto transit = elapsed - std::min(elapsed, std::chrono::microseconds(decodeMicroseconds));
        baseline_.observe(transit, now);
        // Native ping RTT only covers Agent<->Server; small frames also measure
        // the unloaded Server<->Browser leg without absorbing congested queues.
        if (!decodedKeyFrame && transit > std::chrono::microseconds::zero() && pendingBytes_ <= 16 * 1024 &&
            decodeMicroseconds <= 25000 && queueDepth <= 2) {
            unloadedTransit_.observe(transit, now);
        }
        std::size_t delivered = 0;
        bool ordinaryDelivery = true;
        for (auto current = pending_.begin(); current != std::next(found); ++current) {
            delivered += current->bytes;
            ordinaryDelivery = ordinaryDelivery && !keyFrame(current->type) && !repeatedFrame(current->type);
        }
        std::uint64_t ordinaryFlightBytes = 0;
        for (const auto& pending : pending_) {
            if (!keyFrame(pending.type) && !repeatedFrame(pending.type)) {
                ordinaryFlightBytes += pending.bytes;
            }
        }
        // RTT overlap alone is not bandwidth saturation: a stream of 1KB cache
        // Frames can have several outstanding ACKs on an idle link.
        constexpr std::uint64_t minimumCapacityBytes = 16 * 1024;
        const auto effectiveDelivery = deliveryBytesPerSecond_ ? std::min<std::uint64_t>(deliveryBytesPerSecond_, rate_.bitrate / 8) : rate_.bitrate / 8;
        const auto pathBytes = std::max(minimumCapacityBytes, effectiveDelivery * pathDelay().count() / 1000000);
        // When a narrow mid-RTT link stalls past maximumFrameAge, the age guard stops
        // additional sends before flight reaches an optimistic initial BDP.
        const bool ageStalledFlight = ordinaryDelivery && ordinaryFlightBytes >= minimumCapacityBytes &&
                                      transit > maximumFrameAge() && pending_.size() >= 2;
        const bool byteSaturated = ordinaryFlightBytes >= pathBytes || ageStalledFlight;
        const bool retransmitBurstDelivery = byteSaturated && decodeMicroseconds <= 15000 && queueDepth <= 8 &&
                                             transit > pathDelay() + std::chrono::milliseconds(25);
        const bool validDelivery = ordinaryDelivery && !background_ && !background && decodeMicroseconds <= 25000 &&
                                   (queueDepth <= 2 || retransmitBurstDelivery);
        if (validDelivery) {
            const auto flightStarted = pending_.front().sent;
            const bool senderWasIdle = lastAcknowledgedAt_ != Clock::time_point{} &&
                                       flightStarted > lastAcknowledgedAt_ &&
                                       flightStarted - lastAcknowledgedAt_ > std::chrono::milliseconds(250);
            const bool idleGap = deliveryWindowStart_ == Clock::time_point{} || senderWasIdle;
            if (idleGap) {
                resetDeliveryWindow(now);
            } else {
                deliveryWindowBytes_ += delivered;
                ++deliveryWindowAcks_;
                if (byteSaturated) {
                    deliveryWindowSaturatedBytes_ += delivered;
                    ++deliveryWindowSaturatedAcks_;
                    if (transit > pathDelay() + std::chrono::milliseconds(25)) {
                        deliveryWindowCongested_ = true;
                    }
                }
                const auto windowElapsed = std::chrono::duration_cast<std::chrono::microseconds>(now - deliveryWindowStart_);
                if (windowElapsed >= std::chrono::milliseconds(250) && deliveryWindowAcks_ >= 2) {
                    const auto sample = std::min<std::uint64_t>(
                        100000000,
                        deliveryWindowBytes_ * 1000000 / static_cast<std::uint64_t>(windowElapsed.count()));
                    // A single desktop redraw burst inside an otherwise app-limited
                    // 250ms window must not drag the link capacity estimate down.
                    const bool sustainedSaturation =
                        deliveryWindowSaturatedAcks_ >= 3 &&
                        deliveryWindowSaturatedBytes_ * 4 >= deliveryWindowBytes_ * 3;
                    const bool capacityLimiting =
                        (deliveryWindowCongested_ && deliveryWindowSaturatedBytes_ * 2 >= deliveryWindowBytes_) ||
                        sustainedSaturation;
                    if (capacityLimiting) {
                        lastCapacitySample_ = sample;
                        lastCapacitySampleAt_ = now;
                        if (!deliveryBytesPerSecond_) {
                            deliveryBytesPerSecond_ = sample;
                        } else if (sample < deliveryBytesPerSecond_ && transit > maximumFrameAge()) {
                            deliveryBytesPerSecond_ = (deliveryBytesPerSecond_ + sample) / 2;
                        } else {
                            deliveryBytesPerSecond_ = (deliveryBytesPerSecond_ * 3 + sample) / 4;
                        }
                        if (deliveryWindowCongested_ && transit > maximumFrameAge()) {
                            ++narrowWindows_;
                        } else {
                            narrowWindows_ = 0;
                        }
                        if (!probingAboveCeiling_ && narrowWindows_ >= 2 && deliveryBytesPerSecond_ > 0 &&
                            deliveryBytesPerSecond_ * 8 * 6 / 5 < rate_.bitrate) {
                            const auto convergedBps = static_cast<std::uint32_t>(std::clamp<std::uint64_t>(
                                deliveryBytesPerSecond_ * 8 * 9 / 10, kMinimumVideoBitrate, targetBitrate()));
                            const auto convergedCeiling = static_cast<std::uint32_t>(std::clamp<std::uint64_t>(
                                deliveryBytesPerSecond_ * 8, kMinimumVideoBitrate, targetBitrate()));
                            rate_.bitrate = std::min(rate_.bitrate, convergedBps);
                            congestionCeiling_ = congestionCeiling_ ? std::min(*congestionCeiling_, convergedCeiling) : convergedCeiling;
                            probeHold_ = std::min(probeHold_, std::chrono::seconds(8));
                            backoffAfterFrame_ = lastSent_;
                            ++consecutiveBackoffs_;
                            updateFrameRate();
                        }
                    } else {
                        narrowWindows_ = 0;
                        if (deliveryBytesPerSecond_ && sample > deliveryBytesPerSecond_) {
                            // Sustained unsaturated delivery above a stale narrow estimate
                            // smoothly raises the floor without letting short ACK bursts spike it.
                            deliveryBytesPerSecond_ = (deliveryBytesPerSecond_ * 3 + sample) / 4;
                        }
                    }
                    resetDeliveryWindow(now);
                }
            }
        } else {
            resetDeliveryWindow();
        }
        pendingBytes_ -= delivered;
        pending_.erase(pending_.begin(), std::next(found));
        acknowledged_ = frame;
        lastAcknowledgedAt_ = now;
        setReceiver(background, advertisedMaximumPendingFrames);
        if (background_) {
            return true;
        }
        if (!decodedKeyFrame) {
            decodeMicroseconds_ = decodeMicroseconds_ ? (decodeMicroseconds_ * 7 + decodeMicroseconds) / 8 : decodeMicroseconds;
        }
        // Display/compositor jitter adds ACK delay without saturating the path.
        // Require an ordinary byte-saturated flight before reducing bitrate;
        // frame/byte credit and frame age still bound unsaturated delayed work.
        const bool rawNetworkPressure = ordinaryDelivery && byteSaturated && transit > pathDelay() + std::chrono::milliseconds(50);
        // A severe queue stall past maximumFrameAge indicates genuine link
        // collapse or packet-loss recovery; back off immediately instead of
        // waiting for three consecutive stalled ACKs. Ignore marginal single-ACK
        // jitter on small flights so one packet retransmit does not halve bitrate.
        const bool severeStall = rawNetworkPressure &&
                                 (transit > maximumFrameAge() + std::chrono::milliseconds(100) ||
                                  (transit > maximumFrameAge() && ordinaryFlightBytes >= std::max<std::uint64_t>(std::min<std::uint64_t>(64 * 1024, byteWindow()), pathBytes)));
        const bool highRttSingleRetransmit = !severeStall &&
                                             pathDelay() >= std::chrono::milliseconds(80) &&
                                             transit <= pathDelay() * 2 + std::chrono::milliseconds(25) &&
                                             deliveryBytesPerSecond_ > 0 &&
                                             deliveryBytesPerSecond_ * 8 * 10 >= static_cast<std::uint64_t>(rate_.bitrate) * 8;
        const bool networkPressure = rawNetworkPressure && !highRttSingleRetransmit;
        // Browser WebCodecs keeps up to 4 frames in its decode pipeline. Only
        // sustained backlog (>= 4 frames across 6 ACKs) or slow decoding reduces FPS.
        queueBacklogSamples_ = queueDepth >= 4 ? std::min(6u, queueBacklogSamples_ + 1) : 0;
        const bool decoderPressure = decodeMicroseconds_ > 25000 || queueBacklogSamples_ >= 6;
        const bool congested = networkPressure || decoderPressure;
        const bool eligibleForBackoff = frame > backoffAfterFrame_;
        congestionSamples_ = !eligibleForBackoff ? 0
                             : severeStall       ? 3u
                             : congested         ? std::min(3u, congestionSamples_ + 1)
                                                 : 0;
        if (congested) {
            healthySince_.reset();
            cleanProbeSeconds_ = 0;
        } else if (!healthySince_) {
            healthySince_ = now;
        }
        if (eligibleForBackoff && now >= adjustAt_ && congestionSamples_ >= 3) {
            if (networkPressure) {
                const auto preBackoff = rate_.bitrate;
                const auto measuredBps = deliveryBytesPerSecond_ * 8;
                const bool confirmedNarrow = !probingAboveCeiling_ && consecutiveBackoffs_ >= 1 &&
                                             congestionCeiling_.has_value() && deliveryBytesPerSecond_ > 0 &&
                                             measuredBps < static_cast<std::uint64_t>(preBackoff) * 2 / 3;
                const bool freshCapacityFloor = lastCapacitySample_ > 0 &&
                                                now - lastCapacitySampleAt_ <= std::chrono::seconds(2);
                const std::uint64_t liveFloorBps = freshCapacityFloor ? lastCapacitySample_ * 8 * 3 / 4 : 0;
                auto rawSafeCeiling = severeStall ? static_cast<std::uint64_t>(preBackoff) * 2 / 3
                                                  : static_cast<std::uint64_t>(preBackoff) * 4 / 5;
                if (severeStall && confirmedNarrow) {
                    rawSafeCeiling = std::min(rawSafeCeiling, std::max<std::uint64_t>(static_cast<std::uint64_t>(preBackoff) / 8, measuredBps));
                }
                if (freshCapacityFloor && liveFloorBps <= preBackoff) {
                    rawSafeCeiling = std::max(rawSafeCeiling, std::min<std::uint64_t>(preBackoff, lastCapacitySample_ * 8 * 4 / 5));
                }
                const auto safeCeiling = static_cast<std::uint32_t>(std::clamp<std::uint64_t>(
                    rawSafeCeiling, kMinimumVideoBitrate, targetBitrate()));
                const auto abundantBitrate = clarityBudgetBitrate() * 2;
                const auto maxSevereHold = safeCeiling >= abundantBitrate ? std::chrono::seconds(120) : std::chrono::seconds(60);
                if (!congestionCeiling_) {
                    congestionCeiling_ = safeCeiling;
                    probeHold_ = severeStall
                                     ? (safeCeiling >= abundantBitrate ? std::chrono::seconds(30) : std::chrono::seconds(8))
                                     : std::chrono::seconds(6);
                } else {
                    congestionCeiling_ = std::min(*congestionCeiling_, safeCeiling);
                    if (probingAboveCeiling_) {
                        probeHold_ = severeStall
                                         ? std::min(maxSevereHold, probeHold_ * 2)
                                         : std::min(std::chrono::seconds(12), probeHold_ + std::chrono::seconds(4));
                    } else if (severeStall && safeCeiling < abundantBitrate) {
                        // Descending to a genuinely narrow link keeps probing responsive for link recovery.
                        probeHold_ = std::min(probeHold_, std::chrono::seconds(8));
                    }
                }
                auto target = severeStall ? static_cast<std::uint64_t>(preBackoff) * 3 / 5
                                          : static_cast<std::uint64_t>(preBackoff) * 4 / 5;
                if (deliveryBytesPerSecond_) {
                    const auto deliveryScale = severeStall ? 4u : 9u;
                    const auto deliveryDiv = severeStall ? 5u : 10u;
                    const auto stepFloor = (severeStall && confirmedNarrow)
                                               ? static_cast<std::uint64_t>(preBackoff) / 8
                                               : static_cast<std::uint64_t>(preBackoff) / 2;
                    target = std::min(target, std::max<std::uint64_t>(stepFloor, measuredBps * deliveryScale / deliveryDiv));
                }
                if (freshCapacityFloor && liveFloorBps <= preBackoff) {
                    target = std::max(target, std::min<std::uint64_t>(static_cast<std::uint64_t>(preBackoff) * 4 / 5, liveFloorBps));
                    if (preBackoff <= lastCapacitySample_ * 8) {
                        target = std::max(target, liveFloorBps);
                    }
                }
                rate_.bitrate = static_cast<std::uint32_t>(std::clamp<std::uint64_t>(target, kMinimumVideoBitrate, targetBitrate()));
                backoffAfterFrame_ = lastSent_;
                ++consecutiveBackoffs_;
            }
            if (decoderPressure) {
                receiverFrameRate_ = std::max(kMinimumFramesPerSecond, rate_.framesPerSecond * 4 / 5);
            }
            probingAboveCeiling_ = false;
            cleanProbeSeconds_ = 0;
            updateFrameRate();
            congestionSamples_ = 0;
            queueBacklogSamples_ = 0;
            const auto drainCooldown = (networkPressure && severeStall)
                                           ? std::clamp(std::chrono::duration_cast<Clock::duration>(transit),
                                                        Clock::duration(std::chrono::milliseconds(500)),
                                                        Clock::duration(std::chrono::milliseconds(1200)))
                                           : Clock::duration(std::chrono::milliseconds(500));
            adjustAt_ = now + drainCooldown;
        } else if (now >= adjustAt_ && healthySince_ && now - *healthySince_ >= std::chrono::seconds(2)) {
            consecutiveBackoffs_ = 0;
            // Do not inflate target bitrate far above measured link capacity during
            // app-limited small-frame/idle periods once full-FPS clarity is met;
            // allow active probing when actual changed-frame load utilizes at least
            // half of the current bitrate budget or when recovering degraded FPS.
            const auto maxTarget = static_cast<std::uint64_t>(targetBitrate());
            const auto clarityFloor = std::min(maxTarget, clarityBudgetBitrate());
            const bool activeLoad = videoPacingActive_ && videoFrameBytes_ * 8 * rate_.framesPerSecond >= static_cast<std::uint64_t>(rate_.bitrate) / 2;
            const bool canProbeAboveCeiling = !congestionCeiling_ || now - *healthySince_ >= probeHold_;
            const auto measuredCeiling = deliveryBytesPerSecond_ && !activeLoad
                                             ? std::clamp<std::uint64_t>(
                                                   std::max<std::uint64_t>(deliveryBytesPerSecond_ * 8 * 5 / 4,
                                                                           canProbeAboveCeiling ? clarityFloor : 0ull),
                                                   kMinimumVideoBitrate, maxTarget)
                                             : maxTarget;
            const auto ceilingLimit = congestionCeiling_ && !canProbeAboveCeiling
                                          ? static_cast<std::uint64_t>(*congestionCeiling_)
                                          : maxTarget;
            const auto bitrateLimit = static_cast<std::uint32_t>(std::min(ceilingLimit, measuredCeiling));
            if (rate_.bitrate < bitrateLimit) {
                const bool aboveCeiling = congestionCeiling_ && rate_.bitrate >= *congestionCeiling_;
                if (aboveCeiling) {
                    probingAboveCeiling_ = true;
                }
                const bool belowClarity = rate_.bitrate < clarityFloor;
                std::uint32_t incrementDivisor = belowClarity && canProbeAboveCeiling ? 8u : 20u; // +12.5%/s below 60fps floor, +5%/s above
                const bool fastRampAllowed = !congestionCeiling_ || *congestionCeiling_ < clarityBudgetBitrate() * 2;
                if (fastRampAllowed && (aboveCeiling || cleanProbeSeconds_ > 0 || (belowClarity && canProbeAboveCeiling))) {
                    if (activeLoad || belowClarity) {
                        ++cleanProbeSeconds_;
                        if (cleanProbeSeconds_ >= 6) {
                            incrementDivisor = 4; // Sustained clean headroom: +25%/s
                        } else if (cleanProbeSeconds_ >= 4) {
                            incrementDivisor = 8; // Intermediate +12.5%/s
                        }
                    }
                }
                const std::uint32_t minimumStep = belowClarity && canProbeAboveCeiling ? 128000u : 64000u;
                const auto nextBitrate = static_cast<std::uint64_t>(rate_.bitrate) + std::max(minimumStep, rate_.bitrate / incrementDivisor);
                rate_.bitrate = static_cast<std::uint32_t>(std::min<std::uint64_t>(bitrateLimit, nextBitrate));
                if (congestionCeiling_ && rate_.bitrate > *congestionCeiling_) {
                    probingAboveCeiling_ = true;
                }
                if (congestionCeiling_ && rate_.bitrate >= std::min<std::uint64_t>(maxTarget, static_cast<std::uint64_t>(*congestionCeiling_) * 3 / 2)) {
                    congestionCeiling_.reset();
                    probeHold_ = std::chrono::seconds(8);
                    probingAboveCeiling_ = false;
                    if (deliveryBytesPerSecond_ && deliveryBytesPerSecond_ * 8 < rate_.bitrate) {
                        deliveryBytesPerSecond_ = 0;
                    }
                    if (lastCapacitySample_ && lastCapacitySample_ * 8 < rate_.bitrate) {
                        lastCapacitySample_ = 0;
                        lastCapacitySampleAt_ = {};
                    }
                }
                if (rate_.bitrate >= maxTarget) {
                    cleanProbeSeconds_ = 0;
                }
            }
            receiverFrameRate_ = std::min(kMaximumFramesPerSecond, receiverFrameRate_ + 2u);
            updateFrameRate(true, 2u);
            adjustAt_ = now + std::chrono::seconds(1);
        }
        return true;
    }

  private:
    static bool keyFrame(FrameType type) { return type == FrameType::kKeyFrame || type == FrameType::kRepeatedKeyFrame; }
    static bool repeatedFrame(FrameType type) { return type == FrameType::kRepeatedVideo || type == FrameType::kRepeatedKeyFrame; }
    struct Pending {
        std::uint64_t frame;
        Clock::time_point sent;
        std::size_t bytes;
        FrameType type;
    };
    struct WindowedMinDelay {
        static constexpr auto kBucketDuration = std::chrono::seconds(15);
        std::optional<std::chrono::microseconds> current;
        std::optional<std::chrono::microseconds> previous;
        Clock::time_point bucketStart{};
        void reset() noexcept {
            current.reset();
            previous.reset();
            bucketStart = {};
        }
        void observe(std::chrono::microseconds sample, Clock::time_point now) noexcept {
            if (!current || now >= bucketStart + kBucketDuration * 2) {
                previous.reset();
                current = sample;
                bucketStart = now;
                return;
            }
            if (now >= bucketStart + kBucketDuration) {
                previous = current;
                current = sample;
                bucketStart = now;
                return;
            }
            current = std::min(*current, sample);
        }
        std::optional<std::chrono::microseconds> value() const noexcept {
            if (current && previous) {
                return std::min(*current, *previous);
            }
            return current ? current : previous;
        }
        explicit operator bool() const noexcept { return current.has_value() || previous.has_value(); }
    };
    void resetDeliveryWindow(Clock::time_point start = {}) noexcept {
        deliveryWindowStart_ = start;
        deliveryWindowBytes_ = 0;
        deliveryWindowSaturatedBytes_ = 0;
        deliveryWindowAcks_ = 0;
        deliveryWindowSaturatedAcks_ = 0;
        deliveryWindowCongested_ = false;
    }
    std::chrono::microseconds pathDelay() const {
        const auto rt = roundTrip_.value();
        const auto unloaded = unloadedTransit_.value();
        const auto base = baseline_.value();
        const auto measured = rt && unloaded ? std::max(*rt, *unloaded)
                              : unloaded     ? *unloaded
                              : rt           ? *rt
                                             : base.value_or(std::chrono::microseconds(100000));
        return std::clamp(measured, std::chrono::microseconds(1000), std::chrono::microseconds(2000000));
    }
    void setReceiver(bool background, std::uint32_t capacity) {
        clientFrameLimit_ = capacity ? capacity : kDefaultMaximumInFlightFrames;
        if (background != background_) {
            congestionSamples_ = 0;
            queueBacklogSamples_ = 0;
            consecutiveBackoffs_ = 0;
            narrowWindows_ = 0;
            healthySince_.reset();
            lastAcknowledgedAt_ = {};
            resetDeliveryWindow();
            cleanProbeSeconds_ = 0;
            probingAboveCeiling_ = false;
        }
        background_ = background;
    }
    std::uint64_t clarityBudgetBitrate() const noexcept {
        const auto pixels = static_cast<std::uint64_t>(width_) * height_;
        const auto clarityBits = std::max<std::uint64_t>(1024, 3000000ull * pixels / (1920ull * 1080 * 60));
        return clarityBits * kMaximumFramesPerSecond;
    }
    void updateFrameRate(bool recover = false, std::uint32_t recoveryStep = 2) {
        // Prefer fewer readable frames on a narrow path. The bitrate remains
        // bounded by capacity even below the per-frame clarity budget.
        const auto fullClarityBits = std::max<std::uint64_t>(1024, clarityBudgetBitrate() / kMaximumFramesPerSecond);
        const auto effectiveBits = (videoPacingActive_ && partialMotion_ && videoFrameBytes_ > 0)
                                       ? std::clamp<std::uint64_t>(videoFrameBytes_ * 8 * 3 / 2, fullClarityBits / 4, fullClarityBits)
                                       : fullClarityBits;
        auto fps = std::min<std::uint64_t>(receiverFrameRate_, rate_.bitrate / effectiveBits);
        if (encodeMicroseconds_) {
            fps = std::min<std::uint64_t>(fps, 800000ull / encodeMicroseconds_);
        }
        if (decodeMicroseconds_ > 25000) {
            fps = std::min<std::uint64_t>(fps, 800000ull / decodeMicroseconds_);
        }
        const auto target = static_cast<std::uint32_t>(std::clamp<std::uint64_t>(fps, kMinimumFramesPerSecond, kMaximumFramesPerSecond));
        rate_.framesPerSecond = target < rate_.framesPerSecond ? target : recover ? std::min(target, rate_.framesPerSecond + recoveryStep)
                                                                                  : rate_.framesPerSecond;
    }
    Rate rate_;
    std::uint32_t width_ = 1920, height_ = 1080, clientFrameLimit_ = kDefaultMaximumInFlightFrames;
    std::uint32_t receiverFrameRate_ = kMaximumFramesPerSecond;
    std::uint64_t generation_ = 0, acknowledged_ = 0, lastSent_ = 0, backoffAfterFrame_ = 0;
    std::uint64_t lastContentFrame_ = 0;
    std::uint64_t deliveryBytesPerSecond_ = 0, lastCapacitySample_ = 0, deliveryWindowBytes_ = 0, deliveryWindowSaturatedBytes_ = 0, videoFrameBytes_ = 0, encodeMicroseconds_ = 0, decodeMicroseconds_ = 0;
    std::uint32_t deliveryWindowAcks_ = 0, deliveryWindowSaturatedAcks_ = 0, consecutiveBackoffs_ = 0, narrowWindows_ = 0;
    bool videoPacingActive_ = false, partialMotion_ = false, deliveryWindowCongested_ = false;
    std::deque<Pending> pending_;
    std::size_t pendingBytes_ = 0;
    WindowedMinDelay roundTrip_, baseline_, unloadedTransit_;
    Clock::time_point lastAcknowledgedAt_{}, deliveryWindowStart_{}, lastCapacitySampleAt_{}, adjustAt_{};
    std::optional<Clock::time_point> healthySince_;
    std::optional<std::uint32_t> congestionCeiling_;
    std::chrono::seconds probeHold_{std::chrono::seconds(8)};
    std::uint32_t cleanProbeSeconds_ = 0;
    bool probingAboveCeiling_ = false;
    unsigned congestionSamples_ = 0, queueBacklogSamples_ = 0;
    bool background_ = false;
};
} // namespace ultraterimal::agent
