export type DesktopAudioState =
  "unsupported" | "unavailable" | "muted" | "blocked" | "playing";

export interface DesktopAudioConfiguration {
  available: boolean;
  codec: string;
  sampleRate: number;
  channels: number;
}

type AudioContextConstructor = typeof AudioContext;

function resolveAudioContext(): AudioContextConstructor | undefined {
  const globalAudio = globalThis as typeof globalThis & {
    webkitAudioContext?: AudioContextConstructor;
  };
  return globalAudio.AudioContext ?? globalAudio.webkitAudioContext;
}

export class DesktopAudioPlayer {
  private supported = false;
  private codecUnsupported = false;
  private available = true;
  private stopped = false;
  private currentState: DesktopAudioState = "unsupported";
  private context: AudioContext | null = null;
  private gain: GainNode | null = null;
  private decoder: AudioDecoder | null = null;
  private activeSources = new Set<AudioBufferSourceNode>();
  private nextPlaybackTime = 0;
  private unlockController: AbortController | null = null;
  private configureGeneration = 0;
  private cancelProbe: (() => void) | undefined;
  private scratchFloat32: Float32Array | null = null;
  private scratchInt16: Int16Array | null = null;
  private scratchInt32: Int32Array | null = null;
  private scratchUint8: Uint8Array | null = null;

  constructor(
    private muted: boolean,
    private readonly onStateChange: (
      state: DesktopAudioState,
    ) => void = () => {},
  ) {}

  get state(): DesktopAudioState {
    return this.currentState;
  }

  get isSupported(): boolean {
    return this.supported && !this.codecUnsupported;
  }

  setSupported(): void {
    if (this.stopped || this.supported) return;
    if (
      !globalThis.AudioDecoder ||
      !globalThis.EncodedAudioChunk ||
      !resolveAudioContext()
    ) {
      this.codecUnsupported = true;
      this.syncState();
      return;
    }
    this.supported = true;
    if (!this.muted) {
      this.ensureContext();
    }
    this.syncState();
  }

  setMuted(muted: boolean): void {
    if (this.stopped || this.muted === muted) return;
    this.muted = muted;
    if (this.gain) {
      this.gain.gain.value = muted ? 0 : 1;
    }
    if (muted) {
      this.stopActiveSources();
      this.removeUnlockListeners();
    } else if (this.supported && !this.codecUnsupported) {
      this.ensureContext();
      if (this.context && this.context.state !== "running") {
        void this.unlock();
      }
    }
    this.syncState();
  }

  async unlock(): Promise<void> {
    if (
      this.stopped ||
      !this.supported ||
      this.codecUnsupported ||
      this.muted
    ) {
      return;
    }
    const context = this.ensureContext();
    if (!context) return;
    if (context.state !== "running") {
      try {
        await context.resume();
      } catch {
        // Browser still requires an explicit user gesture; keep blocked state.
      }
    }
    if (!this.stopped) {
      this.syncState();
    }
  }

  async configure(config: DesktopAudioConfiguration): Promise<void> {
    if (this.stopped || !this.supported || this.codecUnsupported) return;
    const generation = ++this.configureGeneration;
    this.cancelProbe?.();
    this.cancelProbe = undefined;
    if (!config.available) {
      this.available = false;
      this.closeDecoder();
      this.stopActiveSources();
      this.syncState();
      return;
    }
    this.available = true;
    const decoderConfig: AudioDecoderConfig = {
      codec: config.codec,
      sampleRate: config.sampleRate,
      numberOfChannels: config.channels,
    };
    let probeTimer: ReturnType<typeof setTimeout> | undefined;
    let myCancel: (() => void) | undefined;
    const support = await Promise.race([
      AudioDecoder.isConfigSupported(decoderConfig).catch(() => ({
        supported: false,
      })),
      new Promise<{ supported: boolean }>((resolve) => {
        myCancel = () => {
          clearTimeout(probeTimer);
          probeTimer = undefined;
          resolve({ supported: false });
        };
        this.cancelProbe = myCancel;
        probeTimer = setTimeout(() => resolve({ supported: false }), 3000);
      }),
    ]).finally(() => {
      clearTimeout(probeTimer);
      probeTimer = undefined;
      if (this.cancelProbe === myCancel) {
        this.cancelProbe = undefined;
      }
    });
    if (this.stopped || generation !== this.configureGeneration) return;
    if (!support.supported) {
      this.codecUnsupported = true;
      this.closeDecoder();
      this.stopActiveSources();
      this.syncState();
      return;
    }
    this.closeDecoder();
    this.stopActiveSources();
    if (!this.muted) {
      this.ensureContext();
    }
    const decoder = new AudioDecoder({
      output: (data) => {
        try {
          if (
            this.stopped ||
            decoder !== this.decoder ||
            this.muted ||
            !this.context ||
            !this.gain
          ) {
            return;
          }
          if (this.context.state !== "running") {
            this.syncState();
            return;
          }
          this.scheduleAudioData(data);
        } catch {
          // Ignore malformed/unsupported AudioData frames rather than crashing decoder callback.
        } finally {
          data.close();
        }
      },
      error: () => {
        if (decoder === this.decoder && !this.stopped) {
          this.available = false;
          this.closeDecoder();
          this.stopActiveSources();
          this.syncState();
        }
      },
    });
    try {
      decoder.configure(decoderConfig);
    } catch {
      this.codecUnsupported = true;
      try {
        decoder.close();
      } catch {
        // Ignore close error on failed configure.
      }
      this.syncState();
      return;
    }
    this.decoder = decoder;
    this.syncState();
  }

  decodeFrame(data: Uint8Array, timestampMicroseconds: number): void {
    if (
      this.stopped ||
      !this.supported ||
      this.codecUnsupported ||
      !this.available ||
      this.muted ||
      !this.decoder ||
      this.decoder.state !== "configured" ||
      this.context?.state !== "running" ||
      !data.length
    ) {
      return;
    }
    if ((this.decoder.decodeQueueSize ?? 0) > 64) {
      return;
    }
    try {
      this.decoder.decode(
        new EncodedAudioChunk({
          type: "key",
          timestamp: timestampMicroseconds,
          data,
        }),
      );
    } catch {
      this.available = false;
      this.closeDecoder();
      this.stopActiveSources();
      this.syncState();
    }
  }

  stop(): void {
    if (this.stopped) return;
    this.stopped = true;
    this.configureGeneration++;
    this.cancelProbe?.();
    this.cancelProbe = undefined;
    this.removeUnlockListeners();
    this.closeDecoder();
    this.stopActiveSources();
    this.scratchFloat32 = null;
    this.scratchInt16 = null;
    this.scratchInt32 = null;
    this.scratchUint8 = null;
    if (this.context) {
      void this.context.close().catch(() => {});
      this.context = null;
      this.gain = null;
    }
  }

  private ensureContext(): AudioContext | null {
    if (this.context) return this.context;
    const AudioContextImpl = resolveAudioContext();
    if (!AudioContextImpl) return null;
    let context: AudioContext;
    try {
      context = new AudioContextImpl({
        sampleRate: 48000,
        latencyHint: "interactive",
      });
    } catch {
      try {
        context = new AudioContextImpl({ latencyHint: "interactive" });
      } catch {
        this.codecUnsupported = true;
        return null;
      }
    }
    context.addEventListener?.("statechange", () => {
      if (!this.stopped) {
        if (context.state !== "running") {
          this.nextPlaybackTime = 0;
        }
        this.syncState();
      }
    });
    const gain = context.createGain();
    gain.gain.value = this.muted ? 0 : 1;
    gain.connect(context.destination);
    this.context = context;
    this.gain = gain;
    return context;
  }

  private closeDecoder(): void {
    if (this.decoder && this.decoder.state !== "closed") {
      try {
        this.decoder.close();
      } catch {
        // Ignore decoder close errors during teardown.
      }
    }
    this.decoder = null;
  }

  private stopActiveSources(): void {
    for (const source of this.activeSources) {
      source.onended = null;
      try {
        source.stop();
      } catch {
        // Ignore sources that already stopped.
      }
      source.disconnect();
    }
    this.activeSources.clear();
    this.nextPlaybackTime = 0;
  }

  private scheduleAudioData(data: AudioData): void {
    if (!this.context || !this.gain) return;
    const frames = data.numberOfFrames;
    const channels = data.numberOfChannels;
    const sampleRate = data.sampleRate;
    if (!frames || !channels || !sampleRate) return;

    const now = this.context.currentTime;
    const minLead = 0.005;
    const targetLead = 0.04;
    const maxLead = 0.16;
    if (this.nextPlaybackTime < now + minLead) {
      this.nextPlaybackTime = now + targetLead;
    } else if (this.nextPlaybackTime > now + maxLead) {
      return;
    }

    const buffer = this.context.createBuffer(channels, frames, sampleRate);
    const format = data.format;
    const neededSamples = frames * channels;
    if (format === "f32-planar") {
      for (let ch = 0; ch < channels; ch++) {
        data.copyTo(buffer.getChannelData(ch), {
          planeIndex: ch,
          format: "f32-planar",
        });
      }
    } else if (format === "f32") {
      if (!this.scratchFloat32 || this.scratchFloat32.length < neededSamples) {
        this.scratchFloat32 = new Float32Array(neededSamples);
      }
      const interleaved = this.scratchFloat32.subarray(0, neededSamples);
      data.copyTo(interleaved, { planeIndex: 0, format: "f32" });
      for (let ch = 0; ch < channels; ch++) {
        const channelData = buffer.getChannelData(ch);
        for (let i = 0; i < frames; i++) {
          channelData[i] = interleaved[i * channels + ch] ?? 0;
        }
      }
    } else if (format === "s16-planar") {
      if (!this.scratchInt16 || this.scratchInt16.length < frames) {
        this.scratchInt16 = new Int16Array(frames);
      }
      const plane = this.scratchInt16.subarray(0, frames);
      for (let ch = 0; ch < channels; ch++) {
        data.copyTo(plane, { planeIndex: ch, format: "s16-planar" });
        const channelData = buffer.getChannelData(ch);
        for (let i = 0; i < frames; i++) {
          channelData[i] = (plane[i] ?? 0) / 32768;
        }
      }
    } else if (format === "s16") {
      if (!this.scratchInt16 || this.scratchInt16.length < neededSamples) {
        this.scratchInt16 = new Int16Array(neededSamples);
      }
      const interleaved = this.scratchInt16.subarray(0, neededSamples);
      data.copyTo(interleaved, { planeIndex: 0, format: "s16" });
      for (let ch = 0; ch < channels; ch++) {
        const channelData = buffer.getChannelData(ch);
        for (let i = 0; i < frames; i++) {
          channelData[i] = (interleaved[i * channels + ch] ?? 0) / 32768;
        }
      }
    } else if (format === "s32-planar") {
      if (!this.scratchInt32 || this.scratchInt32.length < frames) {
        this.scratchInt32 = new Int32Array(frames);
      }
      const plane = this.scratchInt32.subarray(0, frames);
      for (let ch = 0; ch < channels; ch++) {
        data.copyTo(plane, { planeIndex: ch, format: "s32-planar" });
        const channelData = buffer.getChannelData(ch);
        for (let i = 0; i < frames; i++) {
          channelData[i] = (plane[i] ?? 0) / 2147483648;
        }
      }
    } else if (format === "s32") {
      if (!this.scratchInt32 || this.scratchInt32.length < neededSamples) {
        this.scratchInt32 = new Int32Array(neededSamples);
      }
      const interleaved = this.scratchInt32.subarray(0, neededSamples);
      data.copyTo(interleaved, { planeIndex: 0, format: "s32" });
      for (let ch = 0; ch < channels; ch++) {
        const channelData = buffer.getChannelData(ch);
        for (let i = 0; i < frames; i++) {
          channelData[i] = (interleaved[i * channels + ch] ?? 0) / 2147483648;
        }
      }
    } else if (format === "u8-planar") {
      if (!this.scratchUint8 || this.scratchUint8.length < frames) {
        this.scratchUint8 = new Uint8Array(frames);
      }
      const plane = this.scratchUint8.subarray(0, frames);
      for (let ch = 0; ch < channels; ch++) {
        data.copyTo(plane, { planeIndex: ch, format: "u8-planar" });
        const channelData = buffer.getChannelData(ch);
        for (let i = 0; i < frames; i++) {
          channelData[i] = ((plane[i] ?? 128) - 128) / 128;
        }
      }
    } else if (format === "u8") {
      if (!this.scratchUint8 || this.scratchUint8.length < neededSamples) {
        this.scratchUint8 = new Uint8Array(neededSamples);
      }
      const interleaved = this.scratchUint8.subarray(0, neededSamples);
      data.copyTo(interleaved, { planeIndex: 0, format: "u8" });
      for (let ch = 0; ch < channels; ch++) {
        const channelData = buffer.getChannelData(ch);
        for (let i = 0; i < frames; i++) {
          channelData[i] =
            ((interleaved[i * channels + ch] ?? 128) - 128) / 128;
        }
      }
    } else {
      return;
    }

    const source = this.context.createBufferSource();
    source.buffer = buffer;
    source.connect(this.gain);
    this.activeSources.add(source);
    source.onended = () => {
      this.activeSources.delete(source);
      source.disconnect();
    };
    source.start(this.nextPlaybackTime);
    this.nextPlaybackTime += buffer.duration;
  }

  private installUnlockListeners(): void {
    if (this.unlockController || !globalThis.window?.addEventListener) return;
    this.unlockController = new AbortController();
    const signal = this.unlockController.signal;
    const trigger = () => {
      void this.unlock();
    };
    window.addEventListener("pointerdown", trigger, {
      signal,
      capture: true,
    });
    window.addEventListener("keydown", trigger, {
      signal,
      capture: true,
    });
  }

  private removeUnlockListeners(): void {
    this.unlockController?.abort();
    this.unlockController = null;
  }

  private syncState(): void {
    let next: DesktopAudioState;
    if (!this.supported || this.codecUnsupported) {
      next = "unsupported";
      this.removeUnlockListeners();
    } else if (this.muted) {
      next = "muted";
      this.removeUnlockListeners();
    } else if (!this.available) {
      next = "unavailable";
      this.removeUnlockListeners();
    } else if (!this.context || this.context.state !== "running") {
      next = "blocked";
      this.installUnlockListeners();
    } else {
      next = "playing";
      this.removeUnlockListeners();
    }

    if (next !== this.currentState) {
      this.currentState = next;
      this.onStateChange(next);
    }
  }
}
