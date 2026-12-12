#include "video.runtime.h"

#include <algorithm>
#include <asio/bind_executor.hpp>
#include <asio/redirect_error.hpp>
#include <asio/use_awaitable.hpp>
#include <chrono>
#include <exception>
#include <future>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <variant>

#include <ruvia/asio_bridge.h>
#include <ruvia/blocking_pool.h>
#include <ruvia/event_loop.h>
#include <ruvia/one_shot.h>
#include <ruvia/task_scope.h>

#include "frame_flow.runtime.h"
#include "platform/windows/deadline_timer.transport.h"
#include "ultraterimal/protocol/desktop_session.protocol.h"
#include "video_worker.runtime.h"

namespace ultraterimal::agent {
namespace {
using VideoClock = std::chrono::steady_clock;
using ReleaseResult = std::pair<DesktopVideoDiagnostics, bool>;

template <typename T>
using PendingJob = ruvia::one_shot_receiver<ruvia::blocking_result<T>>;

template <typename T>
ruvia::task<ruvia::blocking_result<T>> finishJob(PendingJob<T> receiver) {
    auto result = co_await receiver.wait();
    if (!result.has_value()) {
        co_return ruvia::blocking_result<T>::from_status(ruvia::blocking_status::worker_stopping);
    }
    co_return std::move(result).take_value();
}
} // namespace
struct DesktopVideoRuntime::State : std::enable_shared_from_this<State> {
    ruvia::event_loop loop;
    ruvia::blocking_pool& pool;
    std::shared_ptr<DesktopVideoWorker> worker = std::make_shared<DesktopVideoWorker>();
    std::optional<PendingJob<PrefetchedCapture>> pendingPrefetch;
    std::optional<PendingJob<ReleaseResult>> pendingRelease;
    WindowsDeadlineTimer pace;
    std::chrono::steady_clock::time_point nextFrameAt{};
    std::uint32_t display;
    const std::uint32_t serverOptimizationContract;
    const bool serverContinuousFrames;
    std::uint32_t pendingOptimizationContract;
    std::optional<VideoClock::time_point> creditClosedAt;
    std::uint32_t lastCreditWaitMicroseconds = 0, lastBlockingFlags = 0;
    bool stopped = false, pending = false;
    bool reset = false;
    bool baselineRequired = true;
    bool baselineRefresh = false;
    wire::DesktopVideoCapabilities capabilities;
    DesktopFrameFlow flow;
    DesktopVideoDiagnostics diagnostics;
    std::uint64_t publishedVideoFrames = 0, rejectedPrivateVideoFrames = 0, rejectedPrivateJobs = 0;

    void takeWorkerDiagnostics(DesktopVideoDiagnostics snapshot) {
        snapshot.publishedVideoFrames = publishedVideoFrames;
        snapshot.rejectedPrivateVideoFrames = rejectedPrivateVideoFrames;
        snapshot.rejectedPrivateJobs = rejectedPrivateJobs;
        snapshot.ownerRevision = worker->requestedRevision.load();
        diagnostics = std::move(snapshot);
    }
    void rejectPrivate(const std::optional<DesktopVideoUpdate>& result, bool& counted) {
        if (result && !result->frame.data().empty()) {
            // Durable existing reset path: suspend/release must not clear it.
            // The next worker dispatch must rebuild any rejected codec baseline.
            reset = true;
            baselineRequired = true;
        }
        if (counted) {
            return;
        }
        counted = true;
        ++rejectedPrivateJobs;
        rejectedPrivateVideoFrames += result && !result->frame.data().empty();
        diagnostics.rejectedPrivateJobs = rejectedPrivateJobs;
        diagnostics.rejectedPrivateVideoFrames = rejectedPrivateVideoFrames;
    }
    State(ruvia::event_loop owner, ruvia::blocking_pool& blocking, std::uint32_t index, std::uint32_t serverContract, bool continuous, bool desktopAudio) : loop(std::move(owner)), pool(blocking), pace(ruvia::asio_executor(loop)), display(index), serverOptimizationContract(serverContract == 2 ? 2 : 0), serverContinuousFrames(continuous && serverContract == 2), pendingOptimizationContract(serverOptimizationContract) {
        if (display >= 64) {
            throw std::invalid_argument("Desktop display index exceeds limit");
        }
        worker->serverDesktopAudio = desktopAudio;
    }
    ~State() {
        // The last joined job has released its captures. Destroy the native
        // capture and codec on a pool thread before the pool can be joined.
        std::promise<void> released;
        auto completion = released.get_future();
        if (pool.post([owned = std::move(worker), released = std::move(released)]() mutable {
                    owned.reset();
                    released.set_value();
                })
                .accepted()) {
            completion.wait();
        }
    }

    // Start immediately so prefetch overlaps encoding. Keep the runtime alive
    // until the joined job has retired, even if its result is no longer needed.
    template <typename T>
    PendingJob<T> startJob(ruvia::task<ruvia::blocking_result<T>> job) {
        using Result = ruvia::blocking_result<T>;
        auto [completion, receiver] = ruvia::make_one_shot<Result>(loop.worker());
        ruvia::async_start(std::move(job), asio::bind_executor(ruvia::asio_executor(loop),
                                                               [self = shared_from_this(), completion = std::move(completion)](ruvia::task_completion_result<Result>&& outcome) {
                                                                   (void)self;
                                                                   if (auto* result = std::get_if<0>(&outcome)) {
                                                                       (void)completion.complete(std::move(*result));
                                                                   } else {
                                                                       (void)completion.complete(Result::from_error(std::get<1>(outcome)));
                                                                   }
                                                               }));
        return std::move(receiver);
    }

    ruvia::task<ruvia::blocking_result<ReleaseResult>> discardCapture() {
        if (pendingPrefetch) {
            auto receiver = std::move(*pendingPrefetch);
            pendingPrefetch.reset();
            // Drain on the owner Worker, never block a pool thread waiting
            // for another task in the same pool.
            (void)co_await finishJob(std::move(receiver));
        }
        auto release = ruvia::run_blocking_joined(pool, loop.worker(), [owned = worker] {
            owned->discard();
            return ReleaseResult{owned->diagnostics, !owned->encoder};
        });
        co_return co_await std::move(release);
    }
    void releaseCapture() noexcept {
        if (pendingRelease) {
            return;
        }
        try {
            pendingRelease.emplace(startJob(discardCapture()));
        } catch (...) {
            // Best effort during shutdown; final cleanup belongs to ~State().
        }
    }
    static asio::awaitable<std::optional<PrefetchedCapture>> takePrefetch(std::shared_ptr<State> self) {
        if (!self->pendingPrefetch) {
            co_return std::nullopt;
        }
        auto receiver = std::move(*self->pendingPrefetch);
        self->pendingPrefetch.reset();
        auto result = co_await ruvia::as_awaitable(finishJob(std::move(receiver)));
        if (result.status() == ruvia::blocking_status::queue_full || result.status() == ruvia::blocking_status::pool_stopped) {
            co_return std::nullopt;
        }
        co_return std::move(result).take_value();
    }
    static asio::awaitable<void> awaitCaptureRelease(std::shared_ptr<State> self) {
        if (!self->pendingRelease) {
            co_return;
        }
        auto receiver = std::move(*self->pendingRelease);
        self->pendingRelease.reset();
        auto result = co_await ruvia::as_awaitable(finishJob(std::move(receiver)));
        if (result.status() == ruvia::blocking_status::queue_full || result.status() == ruvia::blocking_status::pool_stopped) {
            co_return;
        }
        auto released = std::move(result).take_value();
        self->takeWorkerDiagnostics(std::move(released.first));
        self->baselineRequired = released.second;
    }

    static ruvia::task<void> drain(std::shared_ptr<State> self) {
        // Neither a discarded prefetch nor teardown may mask a worker fault.
        if (self->pendingRelease) {
            (void)co_await finishJob(std::move(*self->pendingRelease));
            self->pendingRelease.reset();
        }
        if (self->pendingPrefetch) {
            (void)co_await finishJob(std::move(*self->pendingPrefetch));
            self->pendingPrefetch.reset();
        }
    }

    ruvia::task<void> convertSlice(const DeferredCpuEncode& deferred, std::uint32_t rowBegin, std::uint32_t rowEnd, bool& allOk) {
        auto convert = ruvia::run_blocking_joined(pool, loop.worker(), [owned = worker, yuvSlot = deferred.yuvSlot, rowBegin, rowEnd, format = deferred.pixelFormat] {
            return owned->convertRowSlice(yuvSlot, rowBegin, rowEnd, format);
        });
        if (!(co_await std::move(convert)).take_value()) {
            allOk = false;
        }
    }
    ruvia::task<bool> convertSlices(const DeferredCpuEncode& deferred, std::size_t sliceCount) {
        const auto pairCount = (deferred.rowEnd - deferred.rowBegin) / 2u;
        bool allOk = true;
        ruvia::task_scope slices(loop.worker());
        std::exception_ptr spawnFailure;
        try {
            for (std::size_t slot = 0; slot < sliceCount; ++slot) {
                const auto rowBegin = deferred.rowBegin + static_cast<std::uint32_t>((pairCount * slot / sliceCount) * 2u);
                const auto rowEnd = deferred.rowBegin + static_cast<std::uint32_t>((pairCount * (slot + 1) / sliceCount) * 2u);
                slices.spawn(convertSlice(deferred, rowBegin, rowEnd, allOk));
            }
        } catch (...) {
            spawnFailure = std::current_exception();
        }
        co_await slices.join();
        if (spawnFailure) {
            std::rethrow_exception(spawnFailure);
        }
        co_return allOk;
    }
    bool requestsOptimization() const {
        return serverOptimizationContract == 2 && pendingOptimizationContract == 2 && capabilities.desktop_optimization_contract() == 2;
    }
    bool requestsContinuousFrames() const {
        return serverContinuousFrames && requestsOptimization() && capabilities.continuous_frames();
    }
    static asio::awaitable<std::optional<DesktopVideoUpdate>> nextOwned(std::shared_ptr<State> self, bool refresh) {
        if (self->pending) {
            throw std::logic_error("Concurrent desktop video reads are not allowed");
        }
        struct Pending {
            bool& value;
            ~Pending() { value = false; }
        } guard{self->pending};
        self->pending = true;
        co_await awaitCaptureRelease(self);
        if (self->stopped) {
            co_return std::nullopt;
        }
        if (self->flow.background()) {
            // Hidden workspaces need neither capture nor pixel copies. A
            // visibility ACK wakes this timer immediately; the bounded wait
            // also lets the owner process pending resize/rebind work.
            self->pace.expiresAfter(std::chrono::milliseconds(250));
        } else {
            if (self->creditClosedAt && self->flow.canEncode(VideoClock::now())) {
                self->nextFrameAt = {};
            }
            self->pace.expiresAt(self->nextFrameAt);
        }
        const auto pacingStarted = VideoClock::now();
        const auto plannedWake = !self->flow.background() && self->nextFrameAt != VideoClock::time_point{} ? std::optional(self->nextFrameAt) : std::nullopt;
        std::error_code error;
        co_await self->pace.asyncWait(asio::redirect_error(asio::use_awaitable, error));
        if (self->stopped || self->flow.background()) {
            self->releaseCapture();
            co_await awaitCaptureRelease(self);
            co_return std::nullopt;
        }
        if (error && error != asio::error::operation_aborted) {
            throw std::system_error(error);
        }
        const auto now = std::chrono::steady_clock::now();
        const bool allowEncode = self->reset || self->baselineRequired || self->flow.canEncode(now);
        const bool baselineRefresh = std::exchange(self->baselineRefresh, false);
        refresh = refresh || baselineRefresh;
        const auto [flowWidth, flowHeight] = self->flow.geometry();
        const bool requestedV2 = self->requestsOptimization();
        const bool requestedContinuous = self->requestsContinuousFrames();
        const auto rate = self->flow.rate();
        DesktopVideoStages initialStages;
        initialStages.pacingCreditWait = DesktopVideoStages::microseconds(pacingStarted, now);
        if (!allowEncode && !self->creditClosedAt) {
            self->creditClosedAt = now;
        }
        if (!allowEncode) {
            self->lastBlockingFlags |= self->flow.snapshot(now).blockingFlags;
        }
        if (allowEncode && self->creditClosedAt) {
            initialStages.pacingCreditWait = DesktopVideoStages::microseconds(*self->creditClosedAt, now);
            self->lastCreditWaitMicroseconds = *initialStages.pacingCreditWait;
            self->creditClosedAt.reset();
        }
        const auto revision = self->worker->requestedRevision.load();
        const bool resetNow = std::exchange(self->reset, false);
        std::optional<PrefetchedCapture> prefetched;
        if (self->pendingPrefetch) {
            auto completed = co_await takePrefetch(self);
            if (!resetNow && !self->stopped && !self->flow.background()) {
                prefetched = std::move(completed);
            }
        }
        const auto queuedAt = VideoClock::now();
        auto prepareOperation = ruvia::run_blocking_joined(self->pool, self->loop.worker(), [owned = self->worker, display = self->display, refresh, reset = resetNow, rate, flowWidth, flowHeight, allowEncode, capabilities = self->capabilities, requestedV2, requestedContinuous, revision, initialStages, queuedAt, prefetched = std::move(prefetched)]() mutable {
            const auto computeStarted = VideoClock::now();
            initialStages.workerQueue = DesktopVideoStages::microseconds(queuedAt, computeStarted);
            return owned->prepare(display, refresh, reset, rate, flowWidth, flowHeight, allowEncode, capabilities, requestedV2, requestedContinuous, revision, initialStages, computeStarted, std::move(prefetched));
        });
        auto step = (co_await ruvia::as_awaitable(std::move(prepareOperation))).take_value();
        if (step.deferredEncode) {
            auto deferred = std::move(*step.deferredEncode);
            bool preconverted = false;
            const auto convertHeight = deferred.rowEnd > deferred.rowBegin ? deferred.rowEnd - deferred.rowBegin : 0u;
            const auto dirtyPixels = static_cast<std::uint64_t>(deferred.width) * convertHeight;
            const auto poolThreads = self->pool.thread_count();
            const auto sliceCount = dirtyPixels >= 640ull * 360 && poolThreads > 1
                                        ? std::clamp<std::size_t>(poolThreads, 1, std::min<std::size_t>(convertHeight / 2, 32))
                                        : (convertHeight == 0 ? 0u : 1u);
            if (convertHeight == 0) {
                preconverted = true;
            } else if (sliceCount > 1) {
                const auto convertStarted = VideoClock::now();
                const bool allOk = co_await ruvia::as_awaitable(self->convertSlices(deferred, sliceCount));
                if (allOk) {
                    const auto elapsed = DesktopVideoStages::microseconds(convertStarted, VideoClock::now());
                    deferred.stages.prepareCpu = std::min(60000000u, deferred.stages.prepareCpu.value_or(0) + elapsed);
                } else {
                    self->worker->resetYuvSlotMetadata(deferred.yuvSlot);
                }
                preconverted = allOk;
            }
            if (preconverted) {
                // Commit YUV slot metadata BEFORE launching concurrent prefetchCapture() + encodeDeferred()
                // so prefetchCapture() reads immutable alternate-slot metadata with zero data race.
                self->worker->commitDeferredYuvMetadata(deferred);
            }
            // Overlap next frame's DXGI capture + direct I420 conversion into the
            // alternate YUV buffer while OpenH264 encodes the current YUV buffer.
            if (preconverted && deferred.canPrefetchNext && poolThreads > 1 && !self->pendingPrefetch &&
                !self->stopped && !self->reset && !self->flow.background()) {
                const std::size_t nextYuvSlot = 1u - deferred.yuvSlot;
                try {
                    auto prefetch = ruvia::run_blocking_joined(self->pool, self->loop.worker(), [owned = self->worker, nextYuvSlot, width = deferred.width, height = deferred.height, epoch = deferred.sourceEpoch, pixelFormat = deferred.pixelFormat] {
                        return owned->prefetchCapture(nextYuvSlot, width, height, epoch, pixelFormat);
                    });
                    self->pendingPrefetch.emplace(self->startJob(std::move(prefetch)));
                } catch (...) {
                    // Prefetch is optional; the next prepare can capture directly.
                }
            }
            auto encodeOperation = ruvia::run_blocking_joined(self->pool, self->loop.worker(), [owned = self->worker, deferred = std::move(deferred), preconverted]() mutable {
                return owned->encodeDeferred(std::move(deferred), preconverted);
            });
            step = (co_await ruvia::as_awaitable(std::move(encodeOperation))).take_value();
        }
        auto result = std::move(step.immediate);
        const auto retryAt = step.retryAt;
        const auto geometryChanged = step.geometryChanged;
        const auto baselineRequired = step.baselineRequired;
        const auto activeV2 = step.activeV2;
        self->takeWorkerDiagnostics(std::move(step.diagnostics));
        bool privateRejected = false;
        self->baselineRequired = baselineRequired;
        if (self->stopped || self->flow.background()) {
            self->rejectPrivate(result, privateRejected);
            self->releaseCapture();
            co_await awaitCaptureRelease(self);
            co_return std::nullopt; // Even a foreground transition during release cannot publish this rejected job.
        }
        if (baselineRefresh && (!result || result->frame.data().empty())) {
            self->baselineRefresh = true;
        }
        self->nextFrameAt = retryAt; // Only capture recovery inserts a retry delay.
        if (self->worker->requestedRevision.load() != revision) {
            self->rejectPrivate(result, privateRejected);
            co_return std::nullopt;
        }
        if (self->stopped || self->reset) {
            self->rejectPrivate(result, privateRejected);
            co_return std::nullopt;
        }
        if (geometryChanged) {
            self->rejectPrivate(result, privateRejected);
            if (!self->flow.setGeometry(geometryChanged->first, geometryChanged->second)) {
                throw DesktopFailure(wire::DesktopFault::INVALID_GEOMETRY, "Desktop dimensions exceed the encoder quality-budget limits");
            }
            self->baselineRequired = true;
            co_return std::nullopt;
        }
        if (result && result->configuration) {
            const bool stillRequested = self->requestsOptimization();
            if (activeV2 != stillRequested) {
                self->rejectPrivate(result, privateRejected);
                self->reset = true;
                self->baselineRequired = true;
                co_return std::nullopt; // Unsent stale Config; rebuild another generation barrier.
            }
        }
        if (result && !result->frame.data().empty()) {
            const auto snapshot = self->flow.snapshot(VideoClock::now());
            auto* sample = &result->flowSample.emplace();
            sample->set_frame_window(snapshot.frameWindow);
            sample->set_byte_window(snapshot.byteWindow);
            sample->set_pending_frames(snapshot.pendingFrames);
            sample->set_pending_bytes(snapshot.pendingBytes);
            sample->set_pressure_bytes(snapshot.pressureBytes);
            sample->set_path_delay_microseconds(snapshot.pathDelayMicroseconds);
            sample->set_oldest_frame_age_microseconds(snapshot.oldestFrameAgeMicroseconds);
            sample->set_delivery_bytes_per_second(snapshot.deliveryBytesPerSecond);
            sample->set_worker_dispatch_microseconds(result->workerDispatchMicroseconds);
            sample->set_credit_wait_microseconds(std::exchange(self->lastCreditWaitMicroseconds, 0));
            sample->set_blocking_flags(snapshot.blockingFlags | std::exchange(self->lastBlockingFlags, 0));
            if (plannedWake && error != asio::error::operation_aborted) {
                sample->set_owner_loop_late_microseconds(DesktopVideoStages::microseconds(*plannedWake, now));
            }
            const auto bytes = result->frame.ByteSizeLong();
            const auto type = result->frame.repeated()    ? (result->frame.key_frame() ? DesktopFrameFlow::FrameType::kRepeatedKeyFrame : DesktopFrameFlow::FrameType::kRepeatedVideo)
                              : result->frame.key_frame() ? DesktopFrameFlow::FrameType::kKeyFrame
                                                          : DesktopFrameFlow::FrameType::kVideo;
            const auto frameProductionUs = std::max(result->productionMicroseconds, result->frame.encode_microseconds());
            self->flow.observeFrame(type, bytes, result->changedPixels, std::chrono::microseconds(frameProductionUs));
            self->flow.sent(result->generation, result->frameId, std::chrono::steady_clock::now(), bytes, type);
            self->diagnostics.publishedVideoFrames = ++self->publishedVideoFrames;
        }
        co_return result;
    }
    static asio::awaitable<bool> resizeOwned(std::shared_ptr<State> self, std::uint32_t width, std::uint32_t height) {
        if (self->pending) {
            throw std::logic_error("Concurrent desktop capture operations are not allowed");
        }
        if (self->stopped || width < 16 || height < 16 || width > 4096 || height > 2160 || width % 2 || height % 2) {
            co_return false;
        }
        struct Pending {
            bool& value;
            ~Pending() { value = false; }
        } guard{self->pending};
        self->pending = true;
        (void)co_await takePrefetch(self);
        co_await awaitCaptureRelease(self);
        auto operation = ruvia::run_blocking_joined(self->pool, self->loop.worker(), [owned = self->worker, width, height] {
            return owned->resize(width, height);
        });
        const bool applied = (co_await ruvia::as_awaitable(std::move(operation))).take_value();
        if (applied) {
            self->nextFrameAt = {};
            self->baselineRequired = true;
        }
        co_return applied;
    }
};
DesktopVideoRuntime::DesktopVideoRuntime(ruvia::event_loop loop, ruvia::blocking_pool& pool, std::uint32_t displayIndex, std::uint32_t serverOptimizationContract, bool serverContinuousFrames, bool serverDesktopAudio) : state_(std::make_shared<State>(std::move(loop), pool, displayIndex, serverOptimizationContract, serverContinuousFrames, serverDesktopAudio)) {}
DesktopVideoRuntime::~DesktopVideoRuntime() { stop(); }
asio::awaitable<std::optional<DesktopVideoUpdate>> DesktopVideoRuntime::next(bool refresh) { return State::nextOwned(state_, refresh); }
asio::awaitable<bool> DesktopVideoRuntime::resize(std::uint32_t width, std::uint32_t height) { return State::resizeOwned(state_, width, height); }
void DesktopVideoRuntime::stop() {
    if (state_->stopped) {
        return;
    }
    state_->stopped = true;
    ++state_->worker->requestedRevision;
    state_->pace.cancel();
    if (!state_->pending) {
        state_->releaseCapture();
    }
}
asio::awaitable<void> DesktopVideoRuntime::shutdown() {
    stop();
    return ruvia::as_awaitable(State::drain(state_));
}
void DesktopVideoRuntime::wake() {
    if (!state_->stopped) {
        state_->pace.cancel();
    }
}
void DesktopVideoRuntime::invalidate() {
    state_->reset = true;
    ++state_->worker->requestedRevision;
    state_->pace.cancel();
}
void DesktopVideoRuntime::observeRoundTrip(std::chrono::microseconds elapsed) {
    state_->flow.observeRoundTrip(elapsed, std::chrono::steady_clock::now());
}
DesktopVideoDiagnostics DesktopVideoRuntime::diagnostics() const {
    auto diagnostics = state_->diagnostics;
    diagnostics.ownerRevision = state_->worker->requestedRevision.load();
    return diagnostics;
}
void DesktopVideoRuntime::setOptimizationContract(std::uint32_t contract) {
    const auto permission = contract == 2 ? 2u : 0u;
    if (state_->pendingOptimizationContract == permission) {
        return;
    }
    state_->pendingOptimizationContract = permission;
    state_->baselineRefresh = true;
    state_->baselineRequired = true;
    ++state_->worker->requestedRevision;
    state_->pace.cancel();
}
void DesktopVideoRuntime::capabilities(const wire::DesktopVideoCapabilities& capabilities) {
    const bool gateChanged = (state_->capabilities.desktop_optimization_contract() == 2) != (capabilities.desktop_optimization_contract() == 2) && state_->serverOptimizationContract == 2;
    const bool continuousChanged = state_->capabilities.continuous_frames() != capabilities.continuous_frames();
    if (gateChanged || continuousChanged) {
        state_->baselineRefresh = true;
        state_->baselineRequired = true;
        ++state_->worker->requestedRevision;
    }
    state_->capabilities = capabilities;
    state_->pace.cancel();
}
void DesktopVideoRuntime::feedback(const wire::QualityFeedback& feedback) {
    const bool wasBackground = state_->flow.background();
    const bool hadCredit = state_->flow.canEncode(std::chrono::steady_clock::now());
    if (!state_->flow.acknowledge(feedback.displayed_generation(), feedback.displayed_frame(),
                                  feedback.decode_microseconds(), feedback.queue_depth(), std::chrono::steady_clock::now(), feedback.background(),
                                  feedback.maximum_pending_video_frames())) {
        return;
    }
    if (wasBackground && !state_->flow.background()) {
        state_->baselineRefresh = true;
        state_->pace.cancel();
    }
    if (feedback.background() != wasBackground) {
        ++state_->worker->requestedRevision;
    }
    if (!wasBackground && state_->flow.background()) {
        state_->pace.cancel();
        if (!state_->pending) {
            state_->releaseCapture();
        }
    }
    if (!hadCredit && state_->flow.canEncode(std::chrono::steady_clock::now())) {
        state_->pace.cancel();
    }
}
} // namespace ultraterimal::agent
