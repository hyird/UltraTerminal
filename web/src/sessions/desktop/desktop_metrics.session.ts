import type { ultraterimal } from "../../generated/session";
import type { DesktopPerformance } from "./desktop.types";
import {
  DesktopVisibleFrameGaps,
  visibleFrameTiming,
} from "./visible_frames.session";

export interface DesktopMetricsContext {
  stopped: boolean;
  visible: boolean;
  generation: number;
  displayedFrame: number;
  observedFrame: number;
  pendingFrames: number;
  bufferedBytes: number;
  receivedQueueBytes: number;
  width: number;
  height: number;
  codec: string;
}

export class DesktopMetricsTracker {
  private readonly visibleFrameGaps = new DesktopVisibleFrameGaps();
  private renderReportAt = 0;
  private observationAnimation: number | undefined;
  private decodeMicroseconds = 0;
  private startedAt = performance.now();
  private firstFrameMilliseconds: number | null = null;
  private displayedCount = 0;
  private presentedCount = 0;
  private decodeTotal = 0;
  private videoBytes = 0;
  private bitrateSince = performance.now();
  private bitrateTimer: ReturnType<typeof setTimeout> | undefined;

  get lastDecodeMicroseconds(): number {
    return this.decodeMicroseconds;
  }

  get firstFrame(): number | null {
    return this.firstFrameMilliseconds;
  }

  clearGaps(): void {
    this.visibleFrameGaps.clear();
  }

  resetGeneration(): void {
    if (this.observationAnimation !== undefined) {
      cancelAnimationFrame(this.observationAnimation);
      this.observationAnimation = undefined;
    }
    this.visibleFrameGaps.clear();
  }

  recordDecoded(
    started: number,
    firstDisplay: boolean,
    canvasResized: boolean,
    snapshot: DesktopMetricsContext,
    onBitrateTick: () => void,
    onPerformanceSample: (sample: DesktopPerformance) => void,
  ): void {
    this.decodeMicroseconds = Math.min(
      1000000,
      Math.round((performance.now() - started) * 1000),
    );
    this.firstFrameMilliseconds ??= performance.now() - this.startedAt;
    this.displayedCount++;
    this.decodeTotal += this.decodeMicroseconds / 1000;
    this.recordVideoBytes(0, onBitrateTick);
    if (firstDisplay || canvasResized) {
      onPerformanceSample({
        framesPerSecond: 0,
        decodeMilliseconds: this.decodeMicroseconds / 1000,
        pendingFrames: snapshot.pendingFrames,
        bufferedBytes: snapshot.bufferedBytes,
        receivedQueueBytes: snapshot.receivedQueueBytes,
        firstFrameMilliseconds: this.firstFrameMilliseconds,
        width: snapshot.width,
        height: snapshot.height,
        codec: snapshot.codec,
      });
    }
  }

  recordVideoBytes(bytes: number, onBitrateTick: () => void): void {
    this.videoBytes += bytes;
    if (this.bitrateTimer !== undefined) return;
    this.bitrateSince = performance.now();
    this.bitrateTimer = setTimeout(onBitrateTick, 1000);
  }

  observeCanvasFrame(
    stopped: boolean,
    visible: boolean,
    generation: number,
    getCurrentState: () => {
      stopped: boolean;
      visible: boolean;
      generation: number;
      displayedFrame: number;
      observedFrame: number;
    },
    onObserved: (displayedFrame: number) => void,
  ): void {
    if (this.observationAnimation !== undefined || stopped || !visible) return;
    this.observationAnimation = requestAnimationFrame((at) => {
      this.observationAnimation = undefined;
      const current = getCurrentState();
      if (
        current.stopped ||
        generation !== current.generation ||
        document.hidden ||
        !current.visible
      )
        return;
      if (current.displayedFrame > current.observedFrame) {
        onObserved(current.displayedFrame);
        this.presentedCount++;
        this.visibleFrameGaps.observe(at);
      }
    });
  }

  publishBitrate(
    snapshot: DesktopMetricsContext,
    onBitrate: (bps: number) => void,
    onPerformanceSample: (sample: DesktopPerformance) => void,
    onDisplayReport: (timing: ultraterimal.wire.IVisibleFrameTiming) => void,
    onScheduleNext: () => void,
  ): void {
    this.bitrateTimer = undefined;
    if (snapshot.stopped) return;
    const now = performance.now();
    const bytes = this.videoBytes;
    this.videoBytes = 0;
    const elapsed = Math.max(1, now - this.bitrateSince);
    const frames = this.displayedCount;
    const presentedFrames = this.presentedCount;
    const decodeMilliseconds = frames ? this.decodeTotal / frames : null;
    if (!frames && !presentedFrames) this.visibleFrameGaps.clear();
    const visibleGaps = this.visibleFrameGaps.summary();
    if (
      now - this.renderReportAt >= 5000 &&
      snapshot.visible &&
      !document.hidden
    ) {
      const timing = visibleFrameTiming(
        visibleGaps,
        (presentedFrames * 1000) / elapsed,
      );
      if (timing) onDisplayReport(timing);
      this.renderReportAt = now;
    }
    onBitrate((bytes * 8000) / elapsed);
    onPerformanceSample({
      framesPerSecond: (presentedFrames * 1000) / elapsed,
      decodeMilliseconds,
      pendingFrames: snapshot.pendingFrames,
      bufferedBytes: snapshot.bufferedBytes,
      receivedQueueBytes: snapshot.receivedQueueBytes,
      firstFrameMilliseconds: this.firstFrameMilliseconds,
      width: snapshot.width,
      height: snapshot.height,
      codec: snapshot.codec,
    });
    this.displayedCount = this.presentedCount = this.decodeTotal = 0;
    this.bitrateSince = now;
    if (bytes || frames || presentedFrames) {
      this.bitrateTimer = setTimeout(onScheduleNext, 1000);
    }
  }

  clear(): void {
    if (this.observationAnimation !== undefined) {
      cancelAnimationFrame(this.observationAnimation);
      this.observationAnimation = undefined;
    }
    this.visibleFrameGaps.clear();
    clearTimeout(this.bitrateTimer);
    this.bitrateTimer = undefined;
    this.videoBytes = 0;
  }
}
