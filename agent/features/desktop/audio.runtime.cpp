#include "audio.runtime.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <objbase.h>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include <windows.h>

#include <ruvia/asio_bridge.h>
#include <ruvia/task.h>
#include <ruvia/worker_signal.h>

#include "audio.protocol.h"
#include "audio_codec.transport.h"
#include "platform/windows/audio_capture.transport.h"

namespace ultraterimal::agent {
namespace {

constexpr std::size_t kMaxBufferedAudioFrames = 6;
constexpr std::size_t kMaxBufferedPcmFloats = kAudioFrameSamples * kAudioChannels * 10;
constexpr unsigned kTrailingSilentFrames = 5;

class ComApartmentGuard {
  public:
    ComApartmentGuard() noexcept {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        initialized_ = (hr == S_OK || hr == S_FALSE);
    }
    ~ComApartmentGuard() {
        if (initialized_) {
            CoUninitialize();
        }
    }
    ComApartmentGuard(const ComApartmentGuard&) = delete;
    ComApartmentGuard& operator=(const ComApartmentGuard&) = delete;

  private:
    bool initialized_ = false;
};

wire::AudioConfig makeAudioConfig(bool available) {
    wire::AudioConfig config;
    config.set_available(available);
    if (available) {
        config.set_codec("opus");
        config.set_sample_rate(kAudioSampleRate);
        config.set_channels(kAudioChannels);
    }
    return config;
}

} // namespace

struct DesktopAudioRuntime::State : std::enable_shared_from_this<State> {
    ruvia::event_loop_ref loop;
    ruvia::worker_signal wake;
    HANDLE stopEvent = nullptr;
    HANDLE controlEvent = nullptr;
    std::mutex mutex;
    std::optional<wire::AudioConfig> pendingConfig;
    std::deque<wire::AudioFrame> frames;
    std::atomic_bool stopThread{false};
    std::atomic_bool captureEnabled{false};
    std::atomic_bool threadRunning{false};
    bool stopped = false;
    std::thread thread;
    std::chrono::steady_clock::time_point epoch = std::chrono::steady_clock::now();
    std::uint64_t lastTimestampUs = 0;

    explicit State(ruvia::event_loop_ref owner)
        : loop(std::move(owner)), wake(loop.worker()),
          stopEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr)),
          controlEvent(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {}

    ~State() {
        if (thread.joinable()) {
            thread.join();
        }
        if (controlEvent) {
            CloseHandle(controlEvent);
            controlEvent = nullptr;
        }
        if (stopEvent) {
            CloseHandle(stopEvent);
            stopEvent = nullptr;
        }
    }

    void signalWake() noexcept {
        (void)loop.worker().defer_completion([weak = weak_from_this()] {
            if (const auto self = weak.lock()) {
                self->wake.notify();
            }
        });
    }

    void publishConfig(bool available) {
        bool notify;
        {
            std::lock_guard lock(mutex);
            if (stopped || !captureEnabled.load(std::memory_order_acquire)) {
                return;
            }
            notify = !pendingConfig && frames.empty();
            pendingConfig = makeAudioConfig(available);
        }
        if (notify) {
            signalWake();
        }
    }

    void publishFrame(wire::AudioFrame frame) {
        bool notify;
        {
            std::lock_guard lock(mutex);
            if (stopped || !captureEnabled.load(std::memory_order_acquire)) {
                return;
            }
            while (frames.size() >= kMaxBufferedAudioFrames) {
                frames.pop_front();
            }
            notify = !pendingConfig && frames.empty();
            frames.push_back(std::move(frame));
        }
        if (notify) {
            signalWake();
        }
    }

    std::uint64_t nextTimestamp(bool resetToWallClock) noexcept {
        const auto nowUs = static_cast<std::uint64_t>(
            std::max<std::int64_t>(1, std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - epoch).count()));
        const std::uint64_t ts = resetToWallClock
                                     ? std::max(nowUs, lastTimestampUs + 1)
                                     : std::max(lastTimestampUs + kAudioFrameDurationMicroseconds, lastTimestampUs + 1);
        lastTimestampUs = ts;
        return ts;
    }

    void waitInterruptible(void* deviceChangeHandle, DWORD timeoutMs, void* extraHandle = nullptr) noexcept {
        if (!stopEvent) {
            Sleep(timeoutMs);
            return;
        }
        HANDLE handles[4]{};
        DWORD count = 0;
        handles[count++] = stopEvent;
        if (controlEvent) {
            handles[count++] = controlEvent;
        }
        if (deviceChangeHandle) {
            handles[count++] = static_cast<HANDLE>(deviceChangeHandle);
        }
        if (extraHandle) {
            handles[count++] = static_cast<HANDLE>(extraHandle);
        }
        (void)WaitForMultipleObjects(count, handles, FALSE, timeoutMs);
    }

    void runCapture() noexcept {
        struct RunningGuard {
            State& state;
            ~RunningGuard() {
                state.threadRunning.store(false, std::memory_order_release);
                state.signalWake();
            }
        } runningGuard{*this};
        try {
            ComApartmentGuard com;
            WindowsAudioCapture capture;
            AudioOpusEncoder encoder;
            std::vector<float> pcm;
            pcm.reserve(kMaxBufferedPcmFloats);
            std::optional<bool> lastAvailable;
            DWORD backoffMs = 500;
            bool inSilence = true;
            unsigned trailingSilent = 0;
            auto lastPacketAt = std::chrono::steady_clock::now();

            while (!stopThread.load(std::memory_order_acquire)) {
                if (!captureEnabled.load(std::memory_order_acquire)) {
                    if (capture.isOpen()) {
                        capture.closeEndpoint();
                    }
                    pcm.clear();
                    encoder.reset();
                    lastAvailable.reset();
                    inSilence = true;
                    trailingSilent = 0;
                    backoffMs = 500;
                    waitInterruptible(nullptr, INFINITE);
                    continue;
                }

                if (!capture.isOpen()) {
                    capture.resetDeviceChangeEvent();
                    if (capture.openDefaultEndpoint()) {
                        backoffMs = 500;
                        lastPacketAt = std::chrono::steady_clock::now();
                        if (lastAvailable != true) {
                            lastAvailable = true;
                            publishConfig(true);
                        }
                    } else {
                        if (lastAvailable != false) {
                            lastAvailable = false;
                            publishConfig(false);
                        }
                        waitInterruptible(capture.deviceChangeHandle(), backoffMs);
                        if (capture.deviceChangeHandle() &&
                            WaitForSingleObject(static_cast<HANDLE>(capture.deviceChangeHandle()), 0) == WAIT_OBJECT_0) {
                            capture.resetDeviceChangeEvent();
                            backoffMs = 500;
                        } else {
                            backoffMs = std::min<DWORD>(backoffMs * 2, 2000);
                        }
                        continue;
                    }
                }

                if (capture.deviceChangeHandle() &&
                    WaitForSingleObject(static_cast<HANDLE>(capture.deviceChangeHandle()), 0) == WAIT_OBJECT_0) {
                    capture.closeEndpoint();
                    capture.resetDeviceChangeEvent();
                    pcm.clear();
                    encoder.reset();
                    inSilence = true;
                    trailingSilent = 0;
                    continue;
                }

                const std::size_t beforeSamples = pcm.size();
                if (!capture.readAvailable(pcm)) {
                    capture.closeEndpoint();
                    pcm.clear();
                    encoder.reset();
                    inSilence = true;
                    trailingSilent = 0;
                    if (lastAvailable != false) {
                        lastAvailable = false;
                        publishConfig(false);
                    }
                    waitInterruptible(capture.deviceChangeHandle(), 200);
                    continue;
                }

                const auto now = std::chrono::steady_clock::now();
                if (pcm.size() > beforeSamples) {
                    lastPacketAt = now;
                } else if (!inSilence && now - lastPacketAt >= std::chrono::milliseconds(20)) {
                    // WASAPI loopback stops advancing packets when all render streams pause;
                    // synthesize zero samples to flush residual tail and trailing silent frames.
                    constexpr std::size_t kChunkFloats = kAudioFrameSamples * kAudioChannels;
                    const std::size_t needed = pcm.size() < kChunkFloats ? (kChunkFloats - pcm.size()) : kChunkFloats;
                    pcm.insert(pcm.end(), needed, 0.0f);
                    lastPacketAt = now;
                }

                if (pcm.size() > kMaxBufferedPcmFloats) {
                    const std::size_t excess = pcm.size() - kMaxBufferedPcmFloats;
                    const std::size_t alignedExcess = (excess / kAudioChannels) * kAudioChannels;
                    pcm.erase(pcm.begin(), pcm.begin() + static_cast<std::ptrdiff_t>(alignedExcess));
                }

                constexpr std::size_t kChunkFloats = kAudioFrameSamples * kAudioChannels;
                std::size_t offset = 0;
                while (pcm.size() - offset >= kChunkFloats &&
                       !stopThread.load(std::memory_order_acquire) &&
                       captureEnabled.load(std::memory_order_acquire)) {
                    const std::span<const float> chunk(pcm.data() + offset, kChunkFloats);
                    offset += kChunkFloats;
                    const bool silent = isAudioSilent(chunk);
                    bool alignWallClock = false;
                    if (!silent) {
                        if (inSilence) {
                            encoder.reset();
                            inSilence = false;
                            alignWallClock = true;
                        }
                        trailingSilent = 0;
                    } else if (inSilence) {
                        continue;
                    } else if (trailingSilent < kTrailingSilentFrames) {
                        ++trailingSilent;
                    } else {
                        inSilence = true;
                        trailingSilent = 0;
                        continue;
                    }

                    auto encoded = encoder.encode(chunk);
                    if (!encoded) {
                        continue;
                    }
                    wire::AudioFrame frame;
                    frame.set_data(std::move(*encoded));
                    frame.set_timestamp_microseconds(nextTimestamp(alignWallClock));
                    publishFrame(std::move(frame));
                }
                if (offset > 0) {
                    pcm.erase(pcm.begin(), pcm.begin() + static_cast<std::ptrdiff_t>(offset));
                }
                if (inSilence && !pcm.empty() && now - lastPacketAt >= std::chrono::milliseconds(40)) {
                    pcm.clear();
                }
                waitInterruptible(capture.deviceChangeHandle(), capture.sampleReadyHandle() ? 40 : 10, capture.sampleReadyHandle());
            }
            capture.closeEndpoint();
        } catch (...) {
            publishConfig(false);
        }
    }

    static ruvia::task<std::optional<DesktopAudioUpdate>> next(std::shared_ptr<State> self) {
        for (;;) {
            {
                std::lock_guard lock(self->mutex);
                if (self->stopped) {
                    co_return std::nullopt;
                }
                if (self->pendingConfig) {
                    DesktopAudioUpdate update;
                    update.config = std::exchange(self->pendingConfig, std::nullopt);
                    co_return update;
                }
                if (!self->frames.empty()) {
                    DesktopAudioUpdate update;
                    update.frame = std::move(self->frames.front());
                    self->frames.pop_front();
                    co_return update;
                }
            }
            co_await self->wake.wait();
        }
    }

    void stopAll() {
        {
            std::lock_guard lock(mutex);
            stopped = true;
            pendingConfig.reset();
            frames.clear();
        }
        captureEnabled.store(false, std::memory_order_release);
        stopThread.store(true, std::memory_order_release);
        if (stopEvent) {
            SetEvent(stopEvent);
        }
        if (controlEvent) {
            SetEvent(controlEvent);
        }
        wake.notify();
    }

    ruvia::task<void> join() {
        while (threadRunning.load(std::memory_order_acquire)) {
            co_await wake.wait();
        }
        if (thread.joinable()) {
            thread.join();
        }
    }
};

DesktopAudioRuntime::DesktopAudioRuntime(ruvia::event_loop_ref loop) : state_(std::make_shared<State>(std::move(loop))) {}
DesktopAudioRuntime::~DesktopAudioRuntime() { stop(); }

void DesktopAudioRuntime::setEnabled(bool enabled) {
    if (state_->stopped || state_->captureEnabled.load(std::memory_order_relaxed) == enabled) {
        return;
    }
    state_->captureEnabled.store(enabled, std::memory_order_release);
    if (!enabled) {
        {
            std::lock_guard lock(state_->mutex);
            state_->pendingConfig.reset();
            state_->frames.clear();
        }
        if (state_->controlEvent) {
            SetEvent(state_->controlEvent);
        }
        return;
    }
    if (!state_->threadRunning.load(std::memory_order_acquire)) {
        if (state_->thread.joinable()) {
            state_->thread.join();
        }
        state_->stopThread.store(false, std::memory_order_release);
        if (state_->stopEvent) {
            ResetEvent(state_->stopEvent);
        }
        state_->threadRunning.store(true, std::memory_order_release);
        try {
            state_->thread = std::thread([state = state_.get()] { state->runCapture(); });
        } catch (...) {
            state_->threadRunning.store(false, std::memory_order_release);
            throw;
        }
    } else if (state_->controlEvent) {
        SetEvent(state_->controlEvent);
    }
}

void DesktopAudioRuntime::stop() { state_->stopAll(); }
asio::awaitable<void> DesktopAudioRuntime::shutdown() {
    stop();
    return ruvia::as_awaitable(state_->join());
}

asio::awaitable<std::optional<DesktopAudioUpdate>> DesktopAudioRuntime::next() {
    return ruvia::as_awaitable(State::next(state_));
}

} // namespace ultraterimal::agent
