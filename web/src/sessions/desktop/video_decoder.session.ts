import type { DesktopVideoDecodeLease } from "./video_queue.session";

export interface PendingDecodeFrame {
  id: number;
  content: number;
  repeated: boolean;
  started: number;
  decodeStarted: number;
  receiveQueueMicroseconds: number;
  lease: DesktopVideoDecodeLease;
}

export type VideoDecoderProbeResult =
  "configured" | "aborted" | "timeout" | "unsupported";

export class DesktopVideoDecoder {
  private decoder: VideoDecoder | null = null;
  private pending = new Map<number, PendingDecodeFrame>();
  private decodeDeadline: ReturnType<typeof setTimeout> | undefined;
  private cancelProbe: (() => void) | undefined;
  private activeGeneration = 0;
  private activeCodec = "";

  get codec(): string {
    return this.activeCodec;
  }

  get hasDecoder(): boolean {
    return this.decoder !== null;
  }

  get isProbing(): boolean {
    return this.cancelProbe !== undefined;
  }

  get pendingCount(): number {
    return this.pending.size;
  }

  cancelPendingProbe(): void {
    this.cancelProbe?.();
    this.cancelProbe = undefined;
  }

  reset(): void {
    this.cancelPendingProbe();
    if (this.decoder && this.decoder.state !== "closed") {
      this.decoder.close();
    }
    this.decoder = null;
    this.clearFirstFrameTimeout();
    this.pending.clear();
  }

  dispose(): void {
    this.reset();
  }

  clearFirstFrameTimeout(): void {
    clearTimeout(this.decodeDeadline);
    this.decodeDeadline = undefined;
  }

  getPending(timestamp: number): PendingDecodeFrame | undefined {
    return this.pending.get(timestamp);
  }

  deletePending(timestamp: number): void {
    this.pending.delete(timestamp);
  }

  canAccept(generation: number): boolean {
    return (
      this.decoder !== null &&
      this.activeGeneration === generation &&
      this.decoder.state === "configured"
    );
  }

  async configureForGeneration(params: {
    generation: number;
    codec: string;
    width: number;
    height: number;
    isCurrent: () => boolean;
    onOutput: (frame: VideoFrame, generation: number) => void;
    onError: (generation: number) => void;
  }): Promise<VideoDecoderProbeResult> {
    const baseConfiguration: VideoDecoderConfig = {
      codec: params.codec,
      codedWidth: params.width,
      codedHeight: params.height,
      optimizeForLatency: true,
    };
    const hardwareConfiguration: VideoDecoderConfig = {
      ...baseConfiguration,
      hardwareAcceleration: "prefer-hardware",
    };
    let supportDeadline: ReturnType<typeof setTimeout> | undefined;
    let myCancel: (() => void) | undefined;
    const probed = await Promise.race([
      (async (): Promise<VideoDecoderConfig | false> => {
        const hwSupport = await VideoDecoder.isConfigSupported(
          hardwareConfiguration,
        ).catch(() => ({ supported: false }));
        if (hwSupport.supported) return hardwareConfiguration;
        if (!params.isCurrent()) return false;
        const baseSupport = await VideoDecoder.isConfigSupported(
          baseConfiguration,
        ).catch(() => ({ supported: false }));
        return baseSupport.supported ? baseConfiguration : false;
      })(),
      new Promise<null>((resolve) => {
        myCancel = () => {
          clearTimeout(supportDeadline);
          supportDeadline = undefined;
          resolve(null);
        };
        this.cancelProbe = myCancel;
        supportDeadline = setTimeout(() => resolve(null), 4000);
      }),
    ]).finally(() => {
      clearTimeout(supportDeadline);
      supportDeadline = undefined;
      if (this.cancelProbe === myCancel) {
        this.cancelProbe = undefined;
      }
    });
    if (!params.isCurrent()) return "aborted";
    if (probed === null) return "timeout";
    if (!probed) return "unsupported";

    const decoder = new VideoDecoder({
      error: () => params.onError(params.generation),
      output: (frame) => params.onOutput(frame, params.generation),
    });
    this.decoder = decoder;
    this.activeGeneration = params.generation;
    this.activeCodec = params.codec;

    const configured = (() => {
      try {
        decoder.configure(probed);
        return true;
      } catch {
        if (probed === hardwareConfiguration) {
          try {
            decoder.configure(baseConfiguration);
            return true;
          } catch {
            return false;
          }
        }
        return false;
      }
    })();
    if (!configured) {
      if (decoder.state !== "closed") decoder.close();
      if (this.decoder === decoder) this.decoder = null;
      return "unsupported";
    }
    return "configured";
  }

  decodeFrame(params: {
    generation: number;
    timestamp: number;
    keyFrame: boolean;
    data: Uint8Array;
    makeEntry: (started: number, decodeStarted: number) => PendingDecodeFrame;
    armFirstFrameTimeout: boolean;
    onFirstFrameTimeout: () => void;
    onDecodeError: () => void;
  }): boolean {
    const decoder = this.decoder;
    if (!decoder || this.activeGeneration !== params.generation) return false;
    const started = performance.now();
    // Chunk construction copies the payload; keep that cost out of the
    // decode-call -> output-entry stage but retain the legacy aggregate.
    const chunk = new EncodedVideoChunk({
      type: params.keyFrame ? "key" : "delta",
      timestamp: params.timestamp,
      data: params.data,
    });
    const decodeStarted = performance.now();
    this.pending.set(
      params.timestamp,
      params.makeEntry(started, decodeStarted),
    );
    try {
      decoder.decode(chunk);
    } catch {
      this.pending.delete(params.timestamp);
      params.onDecodeError();
      return false;
    }
    if (params.armFirstFrameTimeout && this.decodeDeadline === undefined) {
      this.decodeDeadline = setTimeout(() => {
        this.decodeDeadline = undefined;
        if (
          this.decoder === decoder &&
          this.activeGeneration === params.generation
        ) {
          params.onFirstFrameTimeout();
        }
      }, 4000);
    }
    return true;
  }
}
