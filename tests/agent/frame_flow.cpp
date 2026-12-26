#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <iostream>
#include <stdexcept>
#include <vector>

#include "features/desktop/frame_flow.runtime.h"

namespace {
using ultraterimal::agent::DesktopFrameFlow;
using FrameType = DesktopFrameFlow::FrameType;
using namespace std::chrono_literals;
void require(bool value, const char* reason) {
    if (!value) {
        throw std::runtime_error(reason);
    }
}
struct Traffic {
    FrameType type = FrameType::kVideo;
    std::uint32_t fixedBytes = 0; // Zero models a VBV codec; sharp traffic never shrinks with target bitrate.
    std::uint64_t changedPixels = 1920 * 1080;
    std::uint32_t decodeMicroseconds = 1000, queueDepth = 0;
    unsigned delayedFrames = 0;
    std::chrono::microseconds feedbackDelay{};
};
// Finite serial link: actual bytes consume capacity before the RTT-delayed ACK.
// Feedback is FIFO even when delayed; no instantaneous fake ACK delivery.
struct Link {
    DesktopFrameFlow flow;
    struct Ack {
        std::uint64_t frame;
        DesktopFrameFlow::Clock::time_point due;
        std::uint32_t decodeMicroseconds, queueDepth;
    };
    std::deque<Ack> acks;
    DesktopFrameFlow::Clock::time_point now{1s}, wireFree{1s}, encodeAt{};
    std::uint64_t frame = 0;
    std::size_t peakFrames = 0, peakBytes = 0;
    std::vector<DesktopFrameFlow::Clock::time_point> videoTimes;
    std::uint32_t minimumBitrate = DesktopFrameFlow::kTargetVideoBitrate;
    void run(std::chrono::seconds duration, std::uint32_t bytesPerSecond, std::chrono::milliseconds rtt, Traffic traffic = {}) {
        const auto end = now + duration;
        flow.observeRoundTrip(std::chrono::duration_cast<std::chrono::microseconds>(rtt), now);
        while (now < end) {
            while (!acks.empty() && acks.front().due <= now) {
                require(flow.acknowledge(1, acks.front().frame, acks.front().decodeMicroseconds, acks.front().queueDepth, now, false, 128), "Link ACK rejected");
                minimumBitrate = std::min(minimumBitrate, flow.rate().bitrate);
                acks.pop_front();
            }
            if (now >= encodeAt && flow.canEncode(now)) {
                const auto rate = flow.rate();
                const auto bytes = traffic.fixedBytes ? traffic.fixedBytes : std::max(100u, rate.bitrate / (8 * rate.framesPerSecond));
                flow.observeFrame(traffic.type, bytes, traffic.changedPixels, 5ms);
                flow.sent(1, ++frame, now, bytes, traffic.type);
                if (traffic.type == FrameType::kVideo) {
                    videoTimes.push_back(now);
                }
                wireFree = std::max(wireFree, now) + std::chrono::microseconds(static_cast<std::uint64_t>(bytes) * 1000000 / bytesPerSecond);
                const auto delay = traffic.delayedFrames ? traffic.feedbackDelay : 0us;
                if (traffic.delayedFrames) {
                    --traffic.delayedFrames;
                }
                const auto due = wireFree + rtt + std::chrono::microseconds(traffic.decodeMicroseconds) + delay;
                acks.push_back({frame, acks.empty() ? due : std::max(due, acks.back().due), traffic.decodeMicroseconds, traffic.queueDepth});
                encodeAt = now + std::chrono::microseconds(1000000 / rate.framesPerSecond);
                peakFrames = std::max(peakFrames, flow.pendingFrames());
                peakBytes = std::max(peakBytes, flow.pendingBytes());
            }
            now += 1ms;
        }
    }
};

void unsaturatedVideoJitter() {
    Link link;
    link.run(5s, 10000000, 100ms, {.fixedBytes = 5000, .changedPixels = 128 * 64});
    for (unsigned cycle = 0; cycle < 12; ++cycle) {
        link.run(1s, 10000000, 100ms, {.fixedBytes = 5000, .changedPixels = 128 * 64, .delayedFrames = 3, .feedbackDelay = 120ms});
    }
    std::cout << "unsaturated_video_jitter minimum_bitrate=" << link.minimumBitrate << " fps=" << link.flow.rate().framesPerSecond << '\n';
    require(link.minimumBitrate == DesktopFrameFlow::kTargetVideoBitrate, "Unsaturated video display jitter collapsed the clarity budget");
}

void twoHopAsymmetricRttWindowDrag() {
    // Native ping RTT only sees Agent<->Server (80ms), while browser ACKs cross
    // Agent<->Server<->Browser (180ms). A window drag after idle must not mistake
    // the second hop's unloaded 100ms RTT for persistent congestion or trap FPS.
    DesktopFrameFlow flow;
    auto now = DesktopFrameFlow::Clock::time_point{1s};
    flow.observeRoundTrip(80ms, now);
    std::uint64_t id = 0;
    flow.sent(1, ++id, now, 12000, FrameType::kKeyFrame);
    require(flow.acknowledge(1, id, 2000, 0, now + 182ms, false, 128), "Two-hop baseline ACK rejected");
    now += 200ms;
    for (unsigned i = 0; i < 6; ++i) {
        flow.sent(1, ++id, now, 800, FrameType::kRepeatedVideo);
        require(flow.acknowledge(1, id, 1000, 0, now + 181ms, false, 128), "Two-hop idle repeat ACK rejected");
        now += 200ms;
    }
    require(flow.snapshot(now).pathDelayMicroseconds >= 175000, "Two-hop unloaded transit did not raise path delay above one-hop ping RTT");
    std::deque<std::pair<std::uint64_t, DesktopFrameFlow::Clock::time_point>> acks;
    for (unsigned step = 0; step < 4000; ++step) {
        while (!acks.empty() && acks.front().second <= now) {
            require(flow.acknowledge(1, acks.front().first, 1500, 0, now, false, 128), "Two-hop drag ACK rejected");
            acks.pop_front();
        }
        const auto period = std::chrono::microseconds(1000000 / flow.rate().framesPerSecond);
        if ((acks.empty() || now - (acks.back().second - 184ms) >= period) && flow.canEncode(now)) {
            flow.observeFrame(FrameType::kVideo, 18000, 640 * 480, 12ms);
            flow.sent(1, ++id, now, 18000, FrameType::kVideo);
            acks.push_back({id, now + 184ms});
        }
        now += 1ms;
    }
    require(flow.rate().bitrate == DesktopFrameFlow::kTargetVideoBitrate && flow.rate().framesPerSecond >= 50,
            "Two-hop browser RTT falsely triggered congestion backoff during window drag");
}

void normalVbvAfterBurst() {
    // V2 VBV pictures: one oversized changed picture is bounded by byte credit,
    // not by seconds of reduced cadence while the +1 FPS probe revalidates.
    DesktopFrameFlow vbv;
    vbv.observeFrame(FrameType::kVideo, 400000, 1920 * 1080, 5ms);
    require(vbv.rate().framesPerSecond >= 30 && vbv.byteWindow() == 800000, "A single VBV burst reduced cadence or escaped its credit cushion");
    for (unsigned sample = 0; sample < 12; ++sample) {
        const auto rate = vbv.rate();
        vbv.observeFrame(FrameType::kVideo, rate.bitrate / (8 * rate.framesPerSecond), 1920 * 1080, 5ms);
    }
    require(vbv.rate().framesPerSecond == DesktopFrameFlow::kMaximumFramesPerSecond, "Healthy VBV motion did not reach the adaptive cadence ceiling");
    DesktopFrameFlow cpu;
    cpu.observeFrame(FrameType::kVideo, 400000, 1920 * 1080, 40ms);
    for (unsigned sample = 0; sample < 100; ++sample) {
        const auto rate = cpu.rate();
        cpu.observeFrame(FrameType::kVideo, rate.bitrate / (8 * rate.framesPerSecond), 1920 * 1080, 40ms);
    }
    require(cpu.rate().framesPerSecond == 20, "Payload revalidation bypassed sustained encoder pressure");
}

void resolutionRecommendedBitrates() {
    require(DesktopFrameFlow::targetBitrateForGeometry(1280, 720) == 8000000u, "720p target bitrate mismatch");
    require(DesktopFrameFlow::targetBitrateForGeometry(1920, 1080) == 16000000u, "1080p target bitrate mismatch");
    require(DesktopFrameFlow::targetBitrateForGeometry(2560, 1440) == 24000000u, "1440p target bitrate mismatch");
    require(DesktopFrameFlow::targetBitrateForGeometry(3840, 2160) == 32000000u, "4K target bitrate mismatch");
    DesktopFrameFlow flow;
    require(flow.setGeometry(1280, 720) && flow.rate().bitrate == 8000000u, "setGeometry(720p) did not adopt 8 Mbps target");
    require(flow.setGeometry(2560, 1440) && flow.rate().bitrate == 24000000u, "setGeometry(1440p) did not adopt 24 Mbps target");
    require(flow.setGeometry(3840, 2160) && flow.rate().bitrate == 32000000u, "setGeometry(4K) did not adopt 32 Mbps target");
    require(flow.setGeometry(1920, 1080) && flow.rate().bitrate == 16000000u, "setGeometry(1080p) did not clamp back to 16 Mbps");
}

void weakNetworkSevereStallBackoff() {
    // A single severe saturated stall past maximumFrameAge (e.g. packet-loss
    // recovery on a weak link) must immediately reduce bitrate instead of
    // waiting for three separate stalls.
    DesktopFrameFlow flow;
    auto now = DesktopFrameFlow::Clock::time_point{1s};
    flow.observeRoundTrip(20ms, now);
    flow.sent(1, 1, now, 12000, FrameType::kKeyFrame);
    require(flow.acknowledge(1, 1, 1000, 0, now + 22ms, false, 128), "Severe stall baseline ACK failed");
    now += 100ms;
    flow.sent(1, 2, now, 80000, FrameType::kVideo);
    flow.sent(1, 3, now + 16ms, 80000, FrameType::kVideo);
    const auto before = flow.rate().bitrate;
    require(flow.acknowledge(1, 3, 1000, 0, now + 600ms, false, 128), "Severe stall ACK failed");
    require(flow.rate().bitrate <= before * 2 / 3, "Severe saturated stall did not trigger immediate bitrate backoff");
}

void ackCompressionDoesNotInflateDeliveryRate() {
    // Pairs of ACK arrivals compressed to 6ms apart during a ~10 Mbps stream must
    // not let short-interval bursts spike delivery_bps to 30-55 Mbps.
    DesktopFrameFlow flow;
    auto now = DesktopFrameFlow::Clock::time_point{1s};
    flow.observeRoundTrip(12ms, now);
    std::uint64_t id = 0;
    flow.sent(1, ++id, now, 12000, FrameType::kKeyFrame);
    require(flow.acknowledge(1, id, 1000, 0, now + 13ms, false, 128), "ACK compression baseline failed");
    now += 40ms;
    for (unsigned pair = 0; pair < 30; ++pair) {
        const auto firstSent = now;
        flow.observeFrame(FrameType::kVideo, 42000, 1920 * 1080, 10ms);
        flow.sent(1, ++id, firstSent, 42000, FrameType::kVideo);
        const auto firstId = id;
        const auto secondSent = now + 33ms;
        flow.observeFrame(FrameType::kVideo, 42000, 1920 * 1080, 10ms);
        flow.sent(1, ++id, secondSent, 42000, FrameType::kVideo);
        const auto secondId = id;
        require(flow.acknowledge(1, firstId, 1000, 0, secondSent + 12ms, false, 128), "Compressed pair first ACK failed");
        require(flow.acknowledge(1, secondId, 1000, 0, secondSent + 18ms, false, 128), "Compressed pair second ACK failed");
        now += 66ms;
    }
    const auto estimatedBps = static_cast<std::uint64_t>(flow.snapshot(now).deliveryBytesPerSecond) * 8;
    std::cout << "ack_compression_delivery_bps=" << estimatedBps << '\n';
    require(estimatedBps > 0 && estimatedBps <= 14000000, "Compressed 6ms ACK pairs inflated delivery estimate");
}

void singleStallWaveDoesNotTripleSlash() {
    // Multiple frames already in flight before a stall clear in one burst; only
    // one backoff wave should apply instead of stacking (2/3)^3 on the same flight.
    DesktopFrameFlow flow;
    require(flow.setGeometry(2274, 1230), "2274x1230 geometry rejected");
    auto now = DesktopFrameFlow::Clock::time_point{1s};
    flow.observeRoundTrip(12ms, now);
    flow.sent(1, 1, now, 12000, FrameType::kKeyFrame);
    require(flow.acknowledge(1, 1, 1000, 0, now + 13ms, false, 128), "Single wave baseline ACK failed");
    now += 50ms;
    const auto before = flow.rate().bitrate;
    flow.sent(1, 2, now, 90000, FrameType::kVideo);
    flow.sent(1, 3, now + 20ms, 90000, FrameType::kVideo);
    flow.sent(1, 4, now + 40ms, 90000, FrameType::kVideo);
    require(flow.acknowledge(1, 2, 1000, 0, now + 1200ms, false, 128), "Stalled frame 2 ACK failed");
    require(flow.acknowledge(1, 3, 1000, 0, now + 1205ms, false, 128), "Stalled frame 3 ACK failed");
    require(flow.acknowledge(1, 4, 1000, 0, now + 1210ms, false, 128), "Stalled frame 4 ACK failed");
    const auto after = flow.rate().bitrate;
    std::cout << "single_stall_wave before=" << before << " after=" << after << '\n';
    require(after <= before * 2 / 3 && after >= before / 2, "Single stall wave over-cut or under-cut bitrate");
    require(flow.setGeometry(2280, 1230), "Nearby resize rejected");
    require(flow.rate().bitrate == after, "Resize discarded learned congestion ceiling");
}

void cliffLinkAvoidsPeriodicSawtooth() {
    // Model a 2274x1230 link with 12ms RTT whose UDP path stalls for 1.5s whenever
    // offered bitrate crosses 15.5 Mbps. Continuous dragging must learn the safe
    // ceiling instead of rebounding into 19.6 Mbps every ~9 seconds.
    DesktopFrameFlow flow;
    require(flow.setGeometry(2274, 1230), "2274x1230 cliff geometry rejected");
    auto now = DesktopFrameFlow::Clock::time_point{1s};
    flow.observeRoundTrip(12ms, now);
    std::uint64_t id = 0;
    flow.sent(1, ++id, now, 12000, FrameType::kKeyFrame);
    require(flow.acknowledge(1, id, 1000, 0, now + 13ms, false, 128), "Cliff baseline ACK failed");
    now += 40ms;
    struct PendingAck {
        std::uint64_t frame;
        DesktopFrameFlow::Clock::time_point due;
    };
    std::deque<PendingAck> acks;
    DesktopFrameFlow::Clock::time_point encodeAt = now, stallUntil{};
    unsigned stalls = 0;
    std::uint64_t windowBytes = 0;
    auto windowStart = now;
    const auto end = now + 45s;
    while (now < end) {
        while (!acks.empty() && acks.front().due <= now) {
            require(flow.acknowledge(1, acks.front().frame, 1000, 0, now, false, 128), "Cliff ACK failed");
            acks.pop_front();
        }
        if (now - windowStart >= 1s) {
            windowBytes = 0;
            windowStart = now;
        }
        if (now >= encodeAt && flow.canEncode(now)) {
            const auto rate = flow.rate();
            const auto bytes = std::max(1000u, rate.bitrate / (8 * rate.framesPerSecond));
            flow.observeFrame(FrameType::kVideo, bytes, 2274 * 1230, 15ms);
            flow.sent(1, ++id, now, bytes, FrameType::kVideo);
            windowBytes += bytes;
            if (now >= stallUntil && windowBytes * 8 > 15500000ull) {
                stallUntil = now + 1500ms;
                ++stalls;
            }
            const auto due = std::max(now + 14ms, stallUntil);
            acks.push_back({id, acks.empty() ? due : std::max(due, acks.back().due)});
            encodeAt = now + std::chrono::microseconds(1000000 / rate.framesPerSecond);
        }
        now += 1ms;
    }
    std::cout << "cliff_45s stalls=" << stalls << " bitrate=" << flow.rate().bitrate << " fps=" << flow.rate().framesPerSecond << '\n';
    require(stalls <= 2, "Cliff link sawtoothed into repeated periodic stalls");
    require(flow.rate().bitrate >= 8000000u && flow.rate().bitrate <= 15500000u, "Cliff link did not stabilize below the cliff");
}

void midRttNarrowLinkAgeStallBackoff() {
    // On a 150ms RTT narrow link starting at 16 Mbps (optimistic BDP = 300 KB),
    // two ordinary frames totaling 120 KB stall past maximumFrameAge before flight
    // reaches 300 KB. Age-stalled flight must still trigger bitrate backoff.
    DesktopFrameFlow flow;
    auto now = DesktopFrameFlow::Clock::time_point{1s};
    flow.observeRoundTrip(150ms, now);
    flow.sent(1, 1, now, 12000, FrameType::kKeyFrame);
    require(flow.acknowledge(1, 1, 1000, 0, now + 152ms, false, 128), "Mid-RTT baseline ACK failed");
    now += 200ms;
    const auto before = flow.rate().bitrate;
    flow.sent(1, 2, now, 60000, FrameType::kVideo);
    flow.sent(1, 3, now + 33ms, 60000, FrameType::kVideo);
    require(flow.acknowledge(1, 2, 1000, 0, now + 700ms, false, 128), "Mid-RTT age-stalled ACK failed");
    require(flow.rate().bitrate < before, "Age-stalled mid-RTT narrow link failed to back off bitrate");
}

void appLimitedBurstsDoNotPoisonDeliveryOrByteWindow() {
    // Normal 2274x1230 desktop traffic over a 70ms RTT 20 Mbps link: mostly tiny
    // 1.5 KB P-frames with occasional 35 KB redraw bursts. Occasional bursts must
    // not poison delivery_bps downward or collapse byteWindow to 64 KB.
    DesktopFrameFlow flow;
    require(flow.setGeometry(2274, 1230), "2274x1230 geometry rejected");
    auto now = DesktopFrameFlow::Clock::time_point{1s};
    flow.observeRoundTrip(70ms, now);
    std::uint64_t id = 0;
    flow.sent(1, ++id, now, 80000, FrameType::kKeyFrame);
    require(flow.acknowledge(1, id, 2000, 0, now + 72ms, false, 128), "App-limited baseline ACK failed");
    now += 100ms;
    struct PendingAck {
        std::uint64_t frame;
        DesktopFrameFlow::Clock::time_point due;
    };
    std::deque<PendingAck> acks;
    auto nextSend = now;
    unsigned frameCounter = 0;
    const auto end = now + 8s;
    while (now < end) {
        while (!acks.empty() && acks.front().due <= now) {
            require(flow.acknowledge(1, acks.front().frame, 1000, 0, now, false, 128), "App-limited ACK failed");
            acks.pop_front();
        }
        if (now >= nextSend && flow.canEncode(now)) {
            const std::size_t bytes = (frameCounter++ % 15 == 0) ? 35000u : 1500u;
            flow.observeFrame(FrameType::kVideo, bytes, 640 * 360, 8ms);
            flow.sent(1, ++id, now, bytes, FrameType::kVideo);
            acks.push_back({id, now + 72ms});
            nextSend = now + 20ms;
        }
        now += 1ms;
    }
    const auto snap = flow.snapshot(now);
    std::cout << "app_limited_bursts bitrate=" << flow.rate().bitrate << " fps=" << flow.rate().framesPerSecond
              << " byte_window=" << snap.byteWindow << " delivery_bps=" << static_cast<std::uint64_t>(snap.deliveryBytesPerSecond) * 8 << '\n';
    require(flow.rate().bitrate == flow.targetBitrate(), "App-limited desktop bursts reduced target bitrate");
    require(flow.rate().framesPerSecond == DesktopFrameFlow::kMaximumFramesPerSecond, "App-limited desktop bursts reduced FPS");
    require(snap.byteWindow >= 200000, "App-limited desktop bursts collapsed byte window");
}

void desktopRecoversToClarityBudgetWithoutHeavyLoad() {
    // After congestion pushes a 2274x1230 session down to narrow-link rates
    // (~1 Mbps / ~15 FPS), light desktop activity on a clean link must still
    // recover back to the 60 FPS clarity budget instead of being trapped by !activeLoad.
    Link link;
    require(link.flow.setGeometry(2274, 1230), "2274x1230 recovery geometry rejected");
    link.run(20s, 125000, 70ms);
    const auto degraded = link.flow.rate();
    require(degraded.bitrate < 2000000 && degraded.framesPerSecond < 30, "Narrow link did not degrade before light-load recovery");
    // Link is now clean (10 MB/s), but user is only typing/browsing (2 KB frames, !activeLoad).
    link.run(25s, 10000000, 70ms, {.fixedBytes = 2000, .changedPixels = 320 * 180});
    const auto recovered = link.flow.rate();
    std::cout << "light_load_recovery before_bps=" << degraded.bitrate << " before_fps=" << degraded.framesPerSecond
              << " after_bps=" << recovered.bitrate << " after_fps=" << recovered.framesPerSecond << '\n';
    require(recovered.framesPerSecond == DesktopFrameFlow::kMaximumFramesPerSecond, "Light desktop traffic stayed trapped below 60 FPS after congestion cleared");
}

void transientSingleRetransmitJitterOnLightFlightDoesNotHalveBitrate() {
    // On a 70ms RTT link (maximumFrameAge = 320ms), one ACK delayed to 330ms on
    // a light 55 KB flight (small desktop frames) must not trigger immediate severeStall halving.
    DesktopFrameFlow flow;
    require(flow.setGeometry(2274, 1230), "2274x1230 jitter geometry rejected");
    auto now = DesktopFrameFlow::Clock::time_point{1s};
    flow.observeRoundTrip(70ms, now);
    flow.sent(1, 1, now, 12000, FrameType::kKeyFrame);
    require(flow.acknowledge(1, 1, 1000, 0, now + 71ms, false, 128), "Jitter baseline ACK failed");
    now += 100ms;
    const auto before = flow.rate().bitrate;
    for (std::uint64_t id = 2; id <= 16; ++id) {
        flow.observeFrame(FrameType::kVideo, 3500, 320 * 180, 8ms);
        flow.sent(1, id, now + std::chrono::milliseconds((id - 2) * 16), 3500, FrameType::kVideo);
    }
    require(flow.acknowledge(1, 2, 1000, 0, now + 331ms, false, 128), "Single marginal jitter ACK failed");
    require(flow.rate().bitrate == before, "Single marginal retransmit on light flight halved bitrate");
}

void rollingMinRttAvoidsHardExpirySpike() {
    DesktopFrameFlow flow;
    auto now = DesktopFrameFlow::Clock::time_point{1s};
    flow.observeRoundTrip(70ms, now);
    now += 16s;
    flow.observeRoundTrip(70ms, now);
    now += 15s; // 31s total: previous bucket still holds 70ms from t=17s.
    flow.observeRoundTrip(115ms, now);
    const auto pathDelayUs = flow.snapshot(now).pathDelayMicroseconds;
    std::cout << "rolling_min_rtt path_delay_us=" << pathDelayUs << '\n';
    require(pathDelayUs <= 75000, "Hard RTT expiry jumped path delay to a single noisy sample");
}

void generationResetPreservesLearnedLinkCapacity() {
    Link link;
    link.run(20s, 125000, 70ms);
    const auto beforeSnap = link.flow.snapshot(link.now);
    const auto beforeRate = link.flow.rate();
    require(beforeSnap.deliveryBytesPerSecond > 0 && beforeRate.bitrate < 2000000, "Narrow link did not converge before generation switch");
    link.flow.reset(2);
    const auto afterSnap = link.flow.snapshot(link.now);
    const auto afterRate = link.flow.rate();
    require(afterSnap.deliveryBytesPerSecond == beforeSnap.deliveryBytesPerSecond, "Generation switch discarded learned delivery capacity");
    require(afterRate.bitrate == beforeRate.bitrate, "Generation switch discarded learned bitrate");
    require(afterSnap.byteWindow < 200000, "Generation switch reopened optimistic byte window");
}

void retransmitBurstQueueDepthStillMeasuresDeliveryRate() {
    DesktopFrameFlow flow;
    auto now = DesktopFrameFlow::Clock::time_point{1s};
    flow.observeRoundTrip(40ms, now);
    std::uint64_t id = 0;
    flow.sent(1, ++id, now, 12000, FrameType::kKeyFrame);
    require(flow.acknowledge(1, id, 1000, 0, now + 42ms, false, 128), "Retransmit burst baseline ACK failed");
    now += 50ms;
    for (unsigned round = 0; round < 10; ++round) {
        const auto batchStart = now;
        for (unsigned j = 0; j < 4; ++j) {
            flow.observeFrame(FrameType::kVideo, 30000, 1920 * 1080, 5ms);
            flow.sent(1, ++id, batchStart + std::chrono::milliseconds(j * 10), 30000, FrameType::kVideo);
        }
        // Hole repair delivers the 4-frame burst together (queueDepth = 4) with fast decode.
        require(flow.acknowledge(1, id, 2000, 4, batchStart + 120ms, false, 128), "Retransmit burst ACK failed");
        now += 100ms;
    }
    const auto measuredBps = static_cast<std::uint64_t>(flow.snapshot(now).deliveryBytesPerSecond) * 8;
    std::cout << "retransmit_burst_delivery_bps=" << measuredBps << '\n';
    require(measuredBps > 0 && measuredBps <= 16000000, "Retransmit burst queueDepth=4 prevented delivery rate convergence");
}

void highRttRandomLossRetransmitDoesNotCollapseBitrate() {
    // 150ms RTT high-capacity link: delivery rate matches target bitrate (>=80%),
    // so occasional 1-RTT retransmit latency spikes (~300ms) must not slash bitrate.
    DesktopFrameFlow flow;
    require(flow.setGeometry(1280, 720), "720p geometry rejected");
    auto now = DesktopFrameFlow::Clock::time_point{1s};
    flow.observeRoundTrip(150ms, now);
    std::uint64_t id = 0;
    flow.sent(1, ++id, now, 12000, FrameType::kKeyFrame);
    require(flow.acknowledge(1, id, 1000, 0, now + 152ms, false, 128), "High-RTT baseline ACK failed");
    now += 200ms;
    // Pipeline steady 8 Mbps traffic (20 KB every 20 ms at 150 ms RTT) so the
    // flight saturates BDP and measures true delivery capacity before loss.
    std::deque<std::pair<std::uint64_t, DesktopFrameFlow::Clock::time_point>> acks;
    for (unsigned ms = 0; ms < 1500; ++ms) {
        while (!acks.empty() && acks.front().second <= now) {
            require(flow.acknowledge(1, acks.front().first, 1000, 0, now, false, 128), "High-RTT steady ACK failed");
            acks.pop_front();
        }
        if (ms % 20 == 0 && flow.canEncode(now)) {
            flow.observeFrame(FrameType::kVideo, 20000, 1280 * 720, 5ms);
            flow.sent(1, ++id, now, 20000, FrameType::kVideo);
            acks.push_back({id, now + 152ms});
        }
        now += 1ms;
    }
    while (!acks.empty()) {
        now = std::max(now, acks.front().second);
        require(flow.acknowledge(1, acks.front().first, 1000, 0, now, false, 128), "High-RTT drain ACK failed");
        acks.pop_front();
    }
    const auto measuredBps = static_cast<std::uint64_t>(flow.snapshot(now).deliveryBytesPerSecond) * 8;
    std::cout << "high_rtt_delivery_bps=" << measuredBps << '\n';
    require(measuredBps >= 6400000, "High-RTT steady pipeline did not measure >=80% delivery capacity");
    const auto before = flow.rate().bitrate;
    // Inject saturated flight with 1-RTT retransmit transit (~305ms <= 2*150ms + 25ms).
    for (unsigned j = 0; j < 10; ++j) {
        flow.observeFrame(FrameType::kVideo, 20000, 1280 * 720, 5ms);
        flow.sent(1, ++id, now, 20000, FrameType::kVideo);
        now += 20ms;
    }
    require(flow.acknowledge(1, id - 9, 1000, 0, now + 125ms, false, 128), "High-RTT retransmit ACK 1 failed");
    require(flow.acknowledge(1, id - 8, 1000, 0, now + 110ms, false, 128), "High-RTT retransmit ACK 2 failed");
    require(flow.acknowledge(1, id - 7, 1000, 0, now + 95ms, false, 128), "High-RTT retransmit ACK 3 failed");
    require(flow.rate().bitrate == before, "High-RTT single random loss retransmit slashed bitrate");
}

void pishanNarrowUplinkInteractiveDesktop() {
    // Model the measured 皮山县 session: 2274x1230, 68ms RTT, ~1.12 Mbps uplink
    // (140 KB/s), ~18ms OpenH264 software encode.
    DesktopFrameFlow flow;
    require(flow.setGeometry(2274, 1230), "2274x1230 geometry rejected");
    auto now = DesktopFrameFlow::Clock::time_point{1s};
    auto wireFree = now;
    auto encodeAt = now;
    flow.observeRoundTrip(68ms, now);
    struct Ack {
        std::uint64_t frame;
        DesktopFrameFlow::Clock::time_point due;
    };
    std::deque<Ack> acks;
    std::uint64_t id = 0;
    constexpr std::uint32_t kLinkBytesPerSecond = 140000;
    auto runPhase = [&](std::chrono::seconds duration, std::uint32_t frameBytes, std::uint64_t changedPixels, std::size_t& peakBytes) {
        const auto end = now + duration;
        while (now < end) {
            while (!acks.empty() && acks.front().due <= now) {
                require(flow.acknowledge(1, acks.front().frame, 1500, 0, now, false, 128), "Pishan ACK rejected");
                acks.pop_front();
            }
            if (now >= encodeAt && flow.canEncode(now)) {
                const auto rate = flow.rate();
                flow.observeFrame(FrameType::kVideo, frameBytes, changedPixels, 18ms);
                flow.sent(1, ++id, now, frameBytes, FrameType::kVideo);
                wireFree = std::max(wireFree, now) + std::chrono::microseconds(static_cast<std::uint64_t>(frameBytes) * 1000000 / kLinkBytesPerSecond);
                const auto due = wireFree + 68ms + 1500us;
                acks.push_back({id, acks.empty() ? due : std::max(due, acks.back().due)});
                encodeAt = now + std::chrono::microseconds(1000000 / rate.framesPerSecond);
                peakBytes = std::max(peakBytes, flow.pendingBytes());
            }
            now += 1ms;
        }
    };
    std::size_t dragPeakBytes = 0;
    runPhase(3s, 38000, 2274ull * 1230, dragPeakBytes);
    const auto afterDragSnap = flow.snapshot(now);
    const auto afterDragRate = flow.rate();
    std::cout << "pishan_after_drag bitrate=" << afterDragRate.bitrate << " fps=" << afterDragRate.framesPerSecond
              << " delivery_bps=" << static_cast<std::uint64_t>(afterDragSnap.deliveryBytesPerSecond) * 8
              << " byte_window=" << afterDragSnap.byteWindow << " peak_bytes=" << dragPeakBytes << '\n';
    require(afterDragSnap.deliveryBytesPerSecond > 0, "Pishan >250ms narrow-uplink frames lost delivery capacity sampling");
    require(afterDragRate.bitrate >= 750000 && afterDragRate.bitrate <= 1500000,
            "Pishan drag burst did not converge cleanly near narrow uplink capacity");
    require(afterDragSnap.byteWindow <= 45000, "Pishan narrow uplink byte window stayed too large");

    std::size_t uiPeakBytes = 0;
    runPhase(6s, 1800, 360ull * 240, uiPeakBytes);
    const auto afterUiSnap = flow.snapshot(now);
    const auto afterUiRate = flow.rate();
    std::cout << "pishan_after_ui bitrate=" << afterUiRate.bitrate << " fps=" << afterUiRate.framesPerSecond
              << " byte_window=" << afterUiSnap.byteWindow << " peak_bytes=" << uiPeakBytes << '\n';
    require(afterUiRate.framesPerSecond >= 30, "Pishan small partial UI updates stayed locked below 30 FPS");
    require(afterUiRate.bitrate >= 750000, "Pishan partial UI updates regressed bitrate below healthy floor");
    require(uiPeakBytes <= 120000, "Pishan partial UI updates built excessive in-flight backlog");
}

} // namespace
int main() {
    try {
        unsaturatedVideoJitter();
        twoHopAsymmetricRttWindowDrag();
        normalVbvAfterBurst();
        resolutionRecommendedBitrates();
        weakNetworkSevereStallBackoff();
        ackCompressionDoesNotInflateDeliveryRate();
        singleStallWaveDoesNotTripleSlash();
        cliffLinkAvoidsPeriodicSawtooth();
        midRttNarrowLinkAgeStallBackoff();
        appLimitedBurstsDoNotPoisonDeliveryOrByteWindow();
        desktopRecoversToClarityBudgetWithoutHeavyLoad();
        transientSingleRetransmitJitterOnLightFlightDoesNotHalveBitrate();
        rollingMinRttAvoidsHardExpirySpike();
        generationResetPreservesLearnedLinkCapacity();
        retransmitBurstQueueDepthStillMeasuresDeliveryRate();
        highRttRandomLossRetransmitDoesNotCollapseBitrate();
        pishanNarrowUplinkInteractiveDesktop();
        auto now = DesktopFrameFlow::Clock::time_point{1s};
        DesktopFrameFlow flow;
        DesktopFrameFlow motionCredit;
        motionCredit.observeFrame(FrameType::kVideo, 1000, 128 * 64, 40ms);
        motionCredit.observeRoundTrip(10ms, now);
        motionCredit.sent(1, 1, now, 1000, FrameType::kKeyFrame);
        require(motionCredit.acknowledge(1, 1, 1000, 0, now + 10ms), "Motion credit baseline ACK failed");
        motionCredit.observeFrame(FrameType::kVideo, 160000, 128 * 64, 40ms);
        motionCredit.sent(1, 2, now + 33ms, 160000, FrameType::kVideo);
        require(motionCredit.canEncode(now + 34ms), "A normal motion frame exhausted all pipeline credit");
        motionCredit.observeFrame(FrameType::kVideo, 160000, 128 * 64, 40ms);
        motionCredit.sent(1, 3, now + 66ms, 160000, FrameType::kVideo);
        require(!motionCredit.canEncode(now + 67ms) && motionCredit.pendingBytes() == 320000, "Motion allowance escaped its bounded two-frame cushion");
        require(!motionCredit.canEncode(now + 230ms), "Motion cushion disabled the oldest-frame guard");
        require(motionCredit.acknowledge(1, 2, 1000, 0, now + 70ms) && motionCredit.canEncode(now + 70ms), "Motion ACK failed to reopen bounded pipeline credit");
        DesktopFrameFlow continuous;
        continuous.sent(1, 1, now, 1000, FrameType::kKeyFrame);
        require(continuous.acknowledge(1, 1, 350000, 0, now + 10ms), "Cold keyframe ACK failed");
        require(continuous.rate().framesPerSecond == 30, "Cold decoder startup poisoned steady cadence");
        DesktopFrameFlow idleCapacity;
        idleCapacity.observeRoundTrip(80ms, now);
        idleCapacity.sent(1, 1, now, 1000, FrameType::kKeyFrame);
        idleCapacity.sent(1, 2, now + 33333us, 1000, FrameType::kRepeatedVideo);
        idleCapacity.sent(1, 3, now + 66666us, 1000, FrameType::kRepeatedVideo);
        require(idleCapacity.acknowledge(1, 1, 1000, 0, now + 80ms), "Idle capacity baseline ACK failed");
        const auto capacityBeforeIdle = idleCapacity.byteWindow();
        for (std::uint64_t frame = 2; frame <= 36; ++frame) {
            idleCapacity.sent(1, frame + 2, now + 33333us * (frame + 1), 1000, FrameType::kRepeatedVideo);
            require(idleCapacity.acknowledge(1, frame, 1000, 0, now + 33333us * (frame - 1) + 80ms), "Continuous idle ACK failed");
        }
        require(idleCapacity.byteWindow() == capacityBeforeIdle && idleCapacity.rate().framesPerSecond == 30, "Application-limited idle repeats collapsed credit before a window drag");
        idleCapacity.sent(1, 39, now + 1300ms, 50000, FrameType::kVideo);
        require(idleCapacity.canEncode(now + 1301ms), "Idle-to-drag transition was backpressured by idle throughput");
        continuous.sent(1, 2, now + 20ms, 100, FrameType::kRepeatedVideo);
        require(continuous.acknowledge(1, 2, 1000, 0, now + 30ms), "Real repeated frame did not return credit");
        continuous.sent(1, 3, now + 110ms, 1000, FrameType::kVideo);
        require(flow.rate().framesPerSecond == 30 && flow.rate().bitrate == ultraterimal::agent::DesktopFrameFlow::kTargetVideoBitrate, "Desktop did not default to the fixed sharp rate");
        flow.sent(1, 1, now, 4000000, FrameType::kKeyFrame);
        require(!flow.canEncode(now + 1ms), "Oversized IDR did not exhaust byte credit");
        const auto blocked = flow.snapshot(now + 1ms);
        require(blocked.pendingFrames == 1 && blocked.pendingBytes == 4000000 && blocked.pressureBytes == 4000000 && (blocked.blockingFlags & 4) && blocked.oldestFrameAgeMicroseconds == 1000,
                "Flow sampling lost the byte-credit stall and oldest frame age");
        require(!flow.acknowledge(1, 2, 1000, 0, now + 20ms, false, 128), "Future ACK accepted");
        require(!flow.acknowledge(2, 1, 1000, 0, now + 20ms, false, 128), "Wrong-generation ACK accepted");
        require(!flow.acknowledge(1, 1, 1000, 0, now + 20ms, false, 129), "Invalid receiver capacity accepted");
        require(flow.acknowledge(1, 1, 1000, 0, now + 20ms, false, 1) && flow.frameWindow() == 1, "Receiver capacity ignored");
        const auto bitrate = flow.rate().bitrate;
        require(flow.acknowledge(1, 1, 600000, 128, now + 1s, true, 1) && !flow.canEncode(now + 1s), "Repeated ACK did not pause a static desktop");
        require(flow.rate().bitrate == bitrate, "Repeated ACK changed capacity estimate");
        require(flow.acknowledge(1, 1, 1000, 0, now + 2s, false, 128) && flow.canEncode(now + 2s), "Visible static desktop did not resume");
        flow.sent(1, 2, now + 2s, 1000, FrameType::kVideo);
        flow.sent(1, 3, now + 2s, 1000, FrameType::kVideo);
        require(flow.acknowledge(1, 3, 1000, 0, now + 2030ms, false, 128) && flow.pendingBytes() == 0, "Cumulative ACK leaked credit");
        flow.sent(2, 1, now + 3s, 1000, FrameType::kVideo);
        require(!flow.acknowledge(1, 3, 1000, 0, now + 4s), "Retired generation affected flow");
        require(flow.acknowledge(2, 1, 1000, 0, now + 4s), "New baseline ACK failed");
        require(!flow.setGeometry(4096, 4096) && !flow.setGeometry(17, 16), "Invalid geometry accepted");
        DesktopFrameFlow cpu;
        cpu.observeFrame(FrameType::kVideo, 1000, 1920 * 1080, 40ms);
        require(cpu.rate().framesPerSecond <= 20, "Encoding pressure did not reduce capture load");
        DesktopFrameFlow motion;
        motion.observeFrame(FrameType::kKeyFrame, 300000, 1920 * 1080, 350ms);
        require(motion.rate().framesPerSecond == 30, "Codec startup reduced steady motion cadence");
        for (unsigned sample = 0; sample < 24; ++sample) {
            const auto rate = motion.rate();
            motion.observeFrame(FrameType::kVideo, rate.bitrate / (8 * rate.framesPerSecond), 1920 * 1080, 12ms);
        }
        require(motion.rate().framesPerSecond == DesktopFrameFlow::kMaximumFramesPerSecond, "Rate-controlled motion did not reach the adaptive ceiling on an uncongested path");
        DesktopFrameFlow decoder;
        decoder.observeRoundTrip(20ms, now);
        for (std::uint64_t id = 1; id <= 4; ++id) {
            now += 100ms;
            decoder.sent(1, id, now, 1000, FrameType::kVideo);
            require(decoder.acknowledge(1, id, 1000, 3, now + 21ms), "Transient decoder queue ACK rejected");
        }
        require(decoder.rate().framesPerSecond == 30, "Transient queue depth within 4-frame decode pipeline reduced FPS");
        for (std::uint64_t id = 5; id <= 16; ++id) {
            now += 300ms;
            decoder.sent(1, id, now, 1000, FrameType::kVideo);
            require(decoder.acknowledge(1, id, 1000, 4, now + 21ms), "Decoder backlog ACK rejected");
        }
        require(decoder.rate().framesPerSecond < 30 && decoder.rate().bitrate == ultraterimal::agent::DesktopFrameFlow::kTargetVideoBitrate, "Decoder backlog did not reduce capture independently of network bitrate");
        DesktopFrameFlow idle;
        for (std::uint64_t id = 1; id <= 20; ++id) {
            now += 2s;
            idle.sent(1, id, now, 1000, FrameType::kVideo);
            require(idle.acknowledge(1, id, 1000, 0, now + 20ms), "Idle ACK rejected");
        }
        require(idle.rate().framesPerSecond >= 30 && idle.rate().bitrate == ultraterimal::agent::DesktopFrameFlow::kTargetVideoBitrate, "Static idle time was interpreted as narrow capacity");
        Link fast;
        fast.run(12s, 10000000, 20ms);
        std::cout << "fast_12s frames=" << fast.frame << " fps=" << fast.flow.rate().framesPerSecond << '\n';
        require(fast.frame > 660 && fast.frame <= 720 && fast.flow.rate().framesPerSecond == DesktopFrameFlow::kMaximumFramesPerSecond, "Fast path failed to sustain the adaptive FPS ceiling");
        Link distant;
        distant.run(12s, 10000000, 600ms);
        std::cout << "distant_12s frames=" << distant.frame << " fps=" << distant.flow.rate().framesPerSecond << '\n';
        require(distant.frame > 600 && distant.frame <= 720 && distant.flow.rate().framesPerSecond == DesktopFrameFlow::kMaximumFramesPerSecond, "Stable high RTT caused unnecessary rate reduction");
        Link narrow;
        narrow.run(30s, 125000, 40ms);
        require(narrow.flow.rate().bitrate < 2000000 && narrow.flow.rate().framesPerSecond < 30, "Narrow link failed to adapt both bitrate and capture cadence");
        require(narrow.peakFrames <= 128 && narrow.peakBytes <= 4 * 1024 * 1024 + 50000, "Narrow link exceeded bounded flight");
        const auto reduced = narrow.flow.rate();
        narrow.run(25s, 10000000, 40ms);
        std::cout << "recovery_25s_bitrate=" << narrow.flow.rate().bitrate << " fps=" << narrow.flow.rate().framesPerSecond << '\n';
        require(narrow.flow.rate().bitrate > reduced.bitrate * 8 && narrow.flow.rate().framesPerSecond == DesktopFrameFlow::kMaximumFramesPerSecond, "Capacity recovery failed to restore the adaptive FPS ceiling");
        narrow.run(30s, 125000, 40ms);
        require(narrow.flow.rate().bitrate < 2000000 && narrow.flow.rate().framesPerSecond < 30, "Recovery ignored renewed congestion");
        DesktopFrameFlow stalled;
        stalled.sent(1, 1, now, 1000, FrameType::kVideo);
        require(!stalled.canEncode(now + 1s), "Missing ACK did not stop further encoding");
        require(stalled.acknowledge(1, 1, 1000, 0, now + 2s) && stalled.canEncode(now + 2s), "ACK did not resume a stalled window");
        std::cout << "Receiver credit, finite-capacity congestion/recovery, high RTT, idle, CPU pressure and generation safety passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
