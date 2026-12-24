import { expect, test } from "bun:test";
import { ultraterimal } from "../../web/src/generated/session";
import type { DesktopAudioState } from "../../web/src/sessions/desktop/audio.session";
import { DesktopSession } from "../../web/src/sessions/desktop/desktop.session";
import type { DesktopPerformance } from "../../web/src/sessions/desktop/desktop.types";

const wire = ultraterimal.wire;
async function until(predicate: () => boolean): Promise<void> {
  for (let i = 0; i < 100 && !predicate(); i++)
    await new Promise((resolve) => setTimeout(resolve, 0));
  expect(predicate()).toBe(true);
}
function harness(
  options: {
    manualDecodeTimeout?: boolean;
    stalledSupportCodec?: string;
    deferredCodecDetection?: boolean;
    manualPerformance?: boolean;
    pixelRatio?: number;
    initialMuted?: boolean;
    rejectHardwareAcceleration?: boolean;
    throwOnHardwareConfigure?: boolean;
    audioConfigSupported?: boolean;
  } = {},
) {
  const globals = new Map<string, PropertyDescriptor | undefined>();
  const replace = (name: string, value: unknown) => {
    globals.set(name, Object.getOwnPropertyDescriptor(globalThis, name));
    Object.defineProperty(globalThis, name, {
      value,
      configurable: true,
      writable: true,
    });
  };
  const sockets: Socket[] = [];
  class Socket {
    static OPEN = 1;
    readyState = 1;
    bufferedAmount = 0;
    binaryType = "arraybuffer";
    onopen: (() => void) | null = null;
    onmessage: ((event: { data: ArrayBuffer }) => void) | null = null;
    onerror: (() => void) | null = null;
    onclose: ((event: { code: number }) => void) | null = null;
    sent: ultraterimal.wire.Envelope[] = [];
    sequence = 0;
    constructor(readonly url: URL) {
      sockets.push(this);
    }
    send(bytes: Uint8Array) {
      const message = wire.Envelope.decode(bytes);
      this.sent.push(message);
    }
    close() {
      this.readyState = 3;
    }
    push(body: ultraterimal.wire.IEnvelope) {
      const channelId = this.url.pathname.endsWith("control")
        ? "control"
        : "video";
      const bytes = wire.Envelope.encode({
        protocolVersion: 1,
        sessionId: "session",
        channelId,
        sequence: ++this.sequence,
        ...body,
      }).finish();
      this.onmessage?.({ data: new Uint8Array(bytes).buffer });
    }
  }
  const decoders: Decoder[] = [];
  const probedConfigs: VideoDecoderConfig[] = [];
  const codecDetectionReleases: (() => void)[] = [];
  class Decoder {
    static async isConfigSupported(config: VideoDecoderConfig) {
      probedConfigs.push(config);
      if (options.deferredCodecDetection && config.codedWidth === 4096)
        await new Promise<void>((resolve) =>
          codecDetectionReleases.push(resolve),
        );
      if (config.codec === options.stalledSupportCodec)
        await new Promise<void>(() => {});
      if (
        options.rejectHardwareAcceleration &&
        config.hardwareAcceleration === "prefer-hardware"
      )
        return { supported: false, config };
      return { supported: true, config };
    }
    state = "unconfigured";
    chunks: EncodedVideoChunk[] = [];
    configured: VideoDecoderConfig[] = [];
    constructor(private readonly callbacks: VideoDecoderInit) {
      decoders.push(this);
    }
    configure(config: VideoDecoderConfig) {
      this.configured.push(config);
      if (
        options.throwOnHardwareConfigure &&
        config.hardwareAcceleration === "prefer-hardware"
      )
        throw new DOMException("Hardware decoder unavailable");
      this.state = "configured";
    }
    error() {
      this.callbacks.error(new DOMException("Unsupported codec"));
    }
    close() {
      this.state = "closed";
    }
    decode(chunk: EncodedVideoChunk) {
      this.chunks.push(chunk);
    }
    output(
      index = this.chunks.length - 1,
      displayWidth = 256,
      displayHeight = 128,
    ) {
      const timestamp = this.chunks[index]!.timestamp;
      this.callbacks.output({
        timestamp,
        displayWidth,
        displayHeight,
        close() {},
        marker: "video",
      } as unknown as VideoFrame);
    }
  }
  const draws: string[] = [];
  const context = {
    drawImage(image: { marker?: string }) {
      draws.push(image.marker ?? "video");
    },
    clearRect() {},
    putImageData() {},
  };
  const viewport = { clientWidth: 800, clientHeight: 600 };
  const stage = { parentElement: viewport, style: { width: "", height: "" } };
  const makeCanvas = () => {
    let attributes: unknown;
    let width = 256;
    let height = 128;
    let dimensionWrites = 0;
    return {
      get width() {
        return width;
      },
      set width(value: number) {
        dimensionWrites++;
        width = value;
      },
      get height() {
        return height;
      },
      set height(value: number) {
        dimensionWrites++;
        height = value;
      },
      get dimensionWrites() {
        return dimensionWrites;
      },
      resetDimensionWrites() {
        dimensionWrites = 0;
      },
      dataset: {} as Record<string, string>,
      parentElement: stage,
      get attributes() {
        return attributes;
      },
      getContext: (_type: string, options?: unknown) => {
        attributes = options;
        return context;
      },
      closest: () => null,
      style: { removeProperty() {}, setProperty() {} },
    };
  };
  const canvas = makeCanvas();
  let visibilityChanged: (() => void) | undefined;
  const documentMock = {
    hidden: false,
    addEventListener(name: string, listener: () => void) {
      if (name === "visibilitychange") visibilityChanged = listener;
    },
  };
  let clock = 0;
  const publications: (() => void)[] = [];
  let decodeDeadline: (() => void) | undefined;
  if (options.manualDecodeTimeout) {
    const nativeClear = globalThis.clearTimeout;
    replace("clearTimeout", (id: Parameters<typeof clearTimeout>[0]) => {
      if (id === -1) decodeDeadline = undefined;
      else nativeClear(id);
    });
  }
  if (options.manualPerformance) replace("performance", { now: () => clock });
  if (options.manualDecodeTimeout || options.manualPerformance) {
    const nativeTimeout = globalThis.setTimeout;
    replace("setTimeout", (callback: () => void, delay?: number) => {
      if (options.manualPerformance && delay === 1000) {
        publications.push(callback);
        return 0;
      }
      if (options.manualDecodeTimeout && delay === 4000) {
        decodeDeadline = callback;
        return -1;
      }
      return nativeTimeout(callback, delay);
    });
  }
  replace("WebSocket", Socket);
  replace("VideoDecoder", Decoder);
  replace(
    "EncodedVideoChunk",
    class {
      timestamp: number;
      constructor(init: EncodedVideoChunkInit) {
        this.timestamp = init.timestamp;
      }
    },
  );
  replace(
    "ResizeObserver",
    class {
      observe() {}
      disconnect() {}
    },
  );
  replace("location", { href: "https://desktop.test/" });
  replace("document", documentMock);
  replace("window", {
    devicePixelRatio: options.pixelRatio ?? 1,
    matchMedia: () => ({ addEventListener() {} }),
    addEventListener() {},
  });
  const audioDecoders: { chunks: unknown[]; closed: boolean }[] = [];
  replace(
    "AudioDecoder",
    class {
      static async isConfigSupported(config: AudioDecoderConfig) {
        return {
          supported: options.audioConfigSupported !== false,
          config,
        };
      }
      state = "unconfigured";
      decodeQueueSize = 0;
      chunks: unknown[] = [];
      closed = false;
      constructor() {
        audioDecoders.push(this);
      }
      configure() {
        this.state = "configured";
      }
      decode(chunk: unknown) {
        this.chunks.push(chunk);
      }
      close() {
        this.state = "closed";
        this.closed = true;
      }
    },
  );
  replace(
    "EncodedAudioChunk",
    class {
      constructor(public readonly init: EncodedAudioChunkInit) {}
    },
  );
  replace(
    "AudioContext",
    class {
      state = "running";
      currentTime = 0;
      createGain() {
        return { gain: { value: 1 }, connect() {} };
      }
      async close() {}
    },
  );
  replace("requestAnimationFrame", () => 1);
  replace("cancelAnimationFrame", () => {});
  const endings: boolean[] = [];
  const statuses: string[] = [];
  const samples: DesktopPerformance[] = [];
  const bitrates: number[] = [];
  const audioStates: DesktopAudioState[] = [];
  const modeUpdates: {
    modes: { width: number; height: number }[];
    customResolution: boolean | undefined;
  }[] = [];
  const session = new DesktopSession(
    {
      id: "session",
      writeControl: false,
      channels: [
        {
          id: "control",
          purpose: wire.ChannelPurpose.DESKTOP_INPUT,
          ticket: "control-ticket",
        },
        {
          id: "video",
          purpose: wire.ChannelPurpose.DESKTOP_VIDEO,
          ticket: "video-ticket",
        },
      ],
    },
    canvas as unknown as HTMLCanvasElement,
    (status) => statuses.push(status),
    (_hadFrame, retryable) => endings.push(retryable),
    (modes, customResolution) => modeUpdates.push({ modes, customResolution }),
    (bitrate) => bitrates.push(bitrate),
    (sample) => samples.push(sample),
    options.initialMuted ?? false,
    (state) => audioStates.push(state),
  );
  const control = sockets[0]!,
    video = sockets[1]!;
  control.onopen?.();
  video.onopen?.();
  const config = (
    generation: number,
    contract = 2,
    codec = "avc1.42E033",
    width = 256,
    height = 128,
    continuousFrames = false,
    sessionFeatures = 1,
  ) =>
    video.push({
      generation,
      videoConfig: {
        codec,
        width,
        height,
        desktopOptimizationContract: contract,
        continuousFrames,
        sessionCapabilities: {
          minimumVersion: 1,
          maximumVersion: 1,
          features: sessionFeatures,
        },
      },
    });
  const frame = (generation: number, frameId: number) =>
    video.push({
      generation,
      frameId,
      videoFrame: {
        timestampMicroseconds: frameId,
        keyFrame: true,
        data: new Uint8Array([1, 2, 3]),
      },
    });
  const ready = async (
    controlContract = 2,
    videoContract = 2,
    agentContract = 2,
    continuousFrames = false,
  ) => {
    control.push({
      channelReady: {
        purpose: wire.ChannelPurpose.DESKTOP_INPUT,
        desktopOptimizationContract: controlContract,
        continuousFrames,
      },
    });
    video.push({
      channelReady: {
        purpose: wire.ChannelPurpose.DESKTOP_VIDEO,
        desktopOptimizationContract: videoContract,
        continuousFrames,
      },
    });
    config(1, agentContract, "avc1.42E033", 256, 128, continuousFrames);
    await until(() => decoders.length === 1);
    frame(1, 1);
    await until(() => decoders[0]!.chunks.length === 1);
    decoders[0]!.output();
  };
  const activate = async (continuousFrames = false) => {
    await ready(2, 2, 2, continuousFrames);
    config(2, 2, "avc1.42E033", 256, 128, continuousFrames);
    await until(() => decoders.length === 2);
    frame(2, 1);
    await until(() => decoders[1]!.chunks.length === 1);
    decoders[1]!.output();
  };
  return {
    session,
    canvas,
    stage,
    viewport,
    control,
    video,
    config,
    frame,
    ready,
    activate,
    draws,
    decoders,
    probedConfigs,
    audioDecoders,
    audioStates,
    modeUpdates,
    endings,
    statuses,
    releaseCodecDetection() {
      for (const resolve of codecDetectionReleases.splice(0)) resolve();
    },
    samples,
    bitrates,
    advanceClock(milliseconds: number) {
      clock += milliseconds;
    },
    expireDecoder() {
      const expire = decodeDeadline;
      if (!expire) throw new Error("No pending decoder timeout");
      decodeDeadline = undefined;
      expire();
    },
    publishPerformance() {
      const publish = publications.shift();
      if (!publish) throw new Error("No pending performance publication");
      publish();
    },
    documentMock,
    hideDocument() {
      documentMock.hidden = true;
      visibilityChanged?.();
    },
    async dispose() {
      session.stop();
      for (const resolve of codecDetectionReleases.splice(0)) resolve();
      await new Promise((resolve) => setTimeout(resolve, 0));
      for (const [name, descriptor] of globals) {
        if (descriptor) Object.defineProperty(globalThis, name, descriptor);
        else Reflect.deleteProperty(globalThis, name);
      }
    },
  };
}

async function fillDecodeSlots(h: ReturnType<typeof harness>) {
  const decoder = h.decoders.at(-1);
  if (!decoder) throw new Error("Missing decoder");
  for (let frame = 2; frame <= 5; frame++) h.frame(2, frame);
  await until(() => decoder.chunks.length === 5);
  h.frame(2, 6);
  // Let the real serialized receive chain reach its fifth slot acquisition.
  await new Promise((resolve) => setTimeout(resolve, 0));
  expect(decoder.chunks).toHaveLength(5);
}

test("DesktopSession only reports paired after both channels are ready", async () => {
  const h = harness();
  try {
    expect(h.canvas.attributes).toEqual({
      alpha: false,
      desynchronized: false,
    });
    h.control.push({
      channelReady: { purpose: wire.ChannelPurpose.DESKTOP_INPUT },
    });
    await new Promise((resolve) => setTimeout(resolve, 0));
    expect(h.statuses.some((status) => status.includes("通道已配对"))).toBe(
      false,
    );
    h.video.push({
      channelReady: { purpose: wire.ChannelPurpose.DESKTOP_VIDEO },
    });
    await until(() =>
      h.statuses.some((status) => status.includes("通道已配对")),
    );
  } finally {
    await h.dispose();
  }
});

test("DesktopSession rejects non-H.264 video configurations and requests reconnect when decoder stalls", async () => {
  const unsupported = harness();
  try {
    await unsupported.ready();
    unsupported.config(2, 2, "hvc1.1.6.L123.B0");
    await until(() => unsupported.endings.length === 1);
    expect(unsupported.endings).toEqual([false]);
  } finally {
    await unsupported.dispose();
  }

  const stalled = harness({ manualDecodeTimeout: true });
  try {
    stalled.control.push({
      channelReady: { purpose: wire.ChannelPurpose.DESKTOP_INPUT },
    });
    stalled.video.push({
      channelReady: { purpose: wire.ChannelPurpose.DESKTOP_VIDEO },
    });
    stalled.config(1);
    await until(() => stalled.decoders.length === 1);
    stalled.frame(1, 1);
    await until(() => stalled.decoders[0]?.chunks.length === 1);
    stalled.expireDecoder();
    await until(() => stalled.endings.length === 1);
    expect(stalled.endings).toEqual([true]);
    expect(stalled.statuses.at(-1)).toContain("视频解码首帧超时");
  } finally {
    await stalled.dispose();
  }
});

test("DesktopSession fails cleanly when decoder probe stalls", async () => {
  const h = harness({
    manualDecodeTimeout: true,
    stalledSupportCodec: "avc1.42E033",
  });
  try {
    h.control.push({
      channelReady: { purpose: wire.ChannelPurpose.DESKTOP_INPUT },
    });
    h.video.push({
      channelReady: { purpose: wire.ChannelPurpose.DESKTOP_VIDEO },
    });
    h.config(1);
    await until(() =>
      h.probedConfigs.some((config) => config.codec === "avc1.42E033"),
    );
    h.expireDecoder();
    await until(() => h.endings.length === 1);
    expect(h.endings).toEqual([true]);
    expect(h.statuses.at(-1)).toContain("视频解码首帧超时");
  } finally {
    await h.dispose();
  }
});

test("DesktopSession fit preserves aspect ratio in both viewport orientations and native uses physical pixels", async () => {
  const h = harness({ pixelRatio: 2 });
  try {
    await h.ready();
    h.session.setScaleMode("fit");
    expect(h.stage.style).toEqual({ width: "800px", height: "400px" });
    h.viewport.clientWidth = 300;
    h.viewport.clientHeight = 900;
    h.session.setScaleMode("fit");
    expect(h.stage.style).toEqual({ width: "300px", height: "150px" });
    h.config(2, 2, "avc1.42E033", 1080, 1920);
    await until(() => h.decoders.length === 2);
    h.viewport.clientWidth = 800;
    h.viewport.clientHeight = 600;
    h.session.setScaleMode("fit");
    expect(h.stage.style).toEqual({ width: "337.5px", height: "600px" });
    h.session.setScaleMode("native");
    expect(h.stage.style).toEqual({ width: "540px", height: "960px" });
  } finally {
    await h.dispose();
  }
});

test("DesktopSession negotiates video only and acknowledges decoded repeats", async () => {
  const h = harness();
  try {
    await h.activate(true);
    const capabilities = h.control.sent
      .filter((message) => message.desktopVideoCapabilities)
      .at(-1)?.desktopVideoCapabilities;
    expect(capabilities?.continuousFrames).toBe(true);
    h.video.push({
      generation: 2,
      frameId: 2,
      baseFrameId: 1,
      videoFrame: {
        timestampMicroseconds: 2,
        repeated: true,
        data: new Uint8Array([4, 5]),
      },
    });
    await until(() => h.decoders[1]!.chunks.length === 2);
    h.decoders[1]!.output();
    expect(h.draws).toEqual(["video", "video"]);
    const feedback = h.control.sent
      .filter((message) => message.qualityFeedback)
      .at(-1)?.qualityFeedback;
    expect(feedback?.displayedFrame?.toString()).toBe("2");
    h.frame(2, 3);
    await until(() => h.decoders[1]!.chunks.length === 3);
    h.decoders[1]!.output();
    expect(h.draws).toEqual(["video", "video", "video"]);
    expect(h.endings).toEqual([]);
  } finally {
    await h.dispose();
  }
});

test("DesktopSession sustained decode pressure preserves bounded admission and timing", async () => {
  const h = harness({ manualPerformance: true });
  try {
    await h.activate();
    const firstFeedback = h.control.sent.find((m) => m.qualityFeedback);
    expect(firstFeedback?.qualityFeedback).toBeDefined();
    await fillDecodeSlots(h);
    for (let cycle = 0; cycle < 4; cycle++) {
      h.advanceClock(200);
      h.decoders[1]!.output(cycle + 1);
      await until(() => h.decoders[1]!.chunks.length === cycle + 6);
      h.frame(2, cycle + 7);
      await new Promise((resolve) => setTimeout(resolve, 0));
      // A fifth pending image waits for a slot; it is not dropped or decoded.
      expect(h.decoders[1]!.chunks).toHaveLength(cycle + 6);
      h.advanceClock(1000);
      h.publishPerformance();
      const sample = h.samples.at(-1);
      expect(sample?.pendingFrames).toBe(4);
      expect(sample?.receivedQueueBytes).toBeGreaterThan(0);
      expect(sample?.decodeMilliseconds).toBeGreaterThan(50);
      expect(h.bitrates.at(-1)).toBeGreaterThan(0);
    }
    h.session.setVisible(false);
    expect(
      h.control.sent.filter((m) => m.qualityFeedback).at(-1)?.qualityFeedback
        ?.background,
    ).toBe(true);
    h.session.setVisible(true);
    h.config(3);
    await until(() => h.decoders.length === 3);
    h.frame(3, 1);
    await until(() => h.decoders[2]!.chunks.length === 1);
    h.decoders[2]!.output();
    const feedback = h.control.sent
      .filter((m) => m.qualityFeedback)
      .map((m) => m.qualityFeedback);
    expect(feedback.length).toBeGreaterThan(4);
    expect(feedback.some((m) => (m?.queueDepth ?? 0) >= 4)).toBe(true);
    expect(feedback.some((m) => (m?.decodeMicroseconds ?? 0) > 50000)).toBe(
      true,
    );
    expect(feedback.at(-1)?.displayedGeneration?.toString()).toBe("3");
    expect(h.endings).toEqual([]);
  } finally {
    await h.dispose();
  }
});

test("DesktopSession rejects replayed sequence and foreign bindings before decoding", async () => {
  for (const body of [
    { sequence: 1 },
    { sessionId: "foreign" },
    { channelId: "foreign" },
  ]) {
    const h = harness();
    try {
      await h.activate();
      h.video.push({
        ...body,
        generation: 2,
        frameId: 1,
        baseFrameId: 1,
        videoFrame: {
          timestampMicroseconds: 2,
          keyFrame: true,
          data: new Uint8Array([1]),
        },
      });
      await until(() => h.endings.length === 1);
    } finally {
      await h.dispose();
    }
  }
});

test("DesktopSession preserves painted canvas across tab visibility resume and resizes on frame draw", async () => {
  const h = harness();
  try {
    await h.activate();
    h.canvas.resetDimensionWrites();

    h.session.setVisible(false);
    h.session.setVisible(true);
    h.config(3, 2, "avc1.42E033", 256, 128);
    await until(() => h.decoders.length === 3);
    expect(h.canvas.dimensionWrites).toBe(0);
    h.frame(3, 1);
    await until(() => h.decoders[2]!.chunks.length === 1);
    h.decoders[2]!.output(0, 256, 128);
    expect(h.canvas.dimensionWrites).toBe(0);

    h.config(4, 2, "avc1.42E033", 512, 256);
    await until(() => h.decoders.length === 4);
    expect(h.canvas.dimensionWrites).toBe(0);
    expect(h.canvas.width).toBe(256);
    expect(h.canvas.height).toBe(128);
    expect(h.canvas.dataset.sourceWidth).toBe("512");
    expect(h.canvas.dataset.sourceHeight).toBe("256");
    h.frame(4, 1);
    await until(() => h.decoders[3]!.chunks.length === 1);
    h.decoders[3]!.output(0, 512, 256);
    expect(h.canvas.width).toBe(512);
    expect(h.canvas.height).toBe(256);
    expect(h.canvas.dimensionWrites).toBe(2);
    expect(h.endings).toEqual([]);
  } finally {
    await h.dispose();
  }
});

test("DesktopSession gates audio on both server ChannelReady and agent VideoConfig capabilities", async () => {
  const legacy = harness();
  try {
    legacy.control.push({
      channelReady: {
        purpose: wire.ChannelPurpose.DESKTOP_INPUT,
        desktopOptimizationContract: 2,
      },
    });
    legacy.video.push({
      channelReady: {
        purpose: wire.ChannelPurpose.DESKTOP_VIDEO,
        desktopOptimizationContract: 2,
      },
    });
    legacy.config(1, 2, "avc1.42E033", 256, 128, false, 3);
    await until(() => legacy.decoders.length === 1);
    expect(legacy.control.sent.some((m) => m.audioControl)).toBe(false);
    expect(legacy.audioStates).toEqual([]);
  } finally {
    await legacy.dispose();
  }

  const capable = harness();
  try {
    capable.control.push({
      channelReady: {
        purpose: wire.ChannelPurpose.DESKTOP_INPUT,
        desktopOptimizationContract: 2,
        desktopAudio: true,
      },
    });
    capable.video.push({
      channelReady: {
        purpose: wire.ChannelPurpose.DESKTOP_VIDEO,
        desktopOptimizationContract: 2,
      },
    });
    capable.config(1, 2, "avc1.42E033", 256, 128, false, 3);
    await until(() =>
      capable.control.sent.some((m) => m.audioControl?.enabled === true),
    );
    expect(capable.audioStates.at(-1)).toBe("playing");

    capable.control.push({
      audioConfig: {
        available: true,
        codec: "opus",
        sampleRate: 48000,
        channels: 2,
      },
    });
    await until(() => capable.audioDecoders.length === 1);
    capable.control.push({
      audioFrame: {
        data: new Uint8Array([9, 8, 7]),
        timestampMicroseconds: 20000,
      },
    });
    await until(() => capable.audioDecoders[0]!.chunks.length === 1);

    capable.session.setAudioMuted(true);
    expect(
      capable.control.sent.filter((m) => m.audioControl).at(-1)?.audioControl
        ?.enabled,
    ).toBe(false);
    expect(capable.audioStates.at(-1)).toBe("muted");
  } finally {
    await capable.dispose();
  }
});

test("DesktopSession preserves displayed canvas size across second VideoConfig after publishBitrate", async () => {
  const h = harness();
  try {
    h.control.push({
      channelReady: {
        purpose: wire.ChannelPurpose.DESKTOP_INPUT,
        desktopOptimizationContract: 2,
      },
    });
    h.video.push({
      channelReady: {
        purpose: wire.ChannelPurpose.DESKTOP_VIDEO,
        desktopOptimizationContract: 2,
      },
    });
    h.config(1, 2, "avc1.42E033", 256, 128);
    await until(() => h.decoders.length === 1);
    h.frame(1, 1);
    await until(() => h.decoders[0]!.chunks.length === 1);
    h.decoders[0]!.output(0, 256, 128);
    expect(h.canvas.width).toBe(256);
    expect(h.canvas.height).toBe(128);

    // Wait >1s so publishBitrate resets displayedCount to 0.
    await new Promise((resolve) => setTimeout(resolve, 1100));

    h.config(2, 2, "avc1.42E033", 512, 256);
    await until(() => h.decoders.length === 2);
    expect(h.canvas.width).toBe(256);
    expect(h.canvas.height).toBe(128);
    expect(h.canvas.dataset.sourceWidth).toBe("512");
    expect(h.canvas.dataset.sourceHeight).toBe("256");
  } finally {
    await h.dispose();
  }
});

test("DesktopSession reports zero dimensions until first frame draws and preserves old dimensions across resize config", async () => {
  const h = harness({ manualPerformance: true });
  try {
    h.control.push({
      channelReady: {
        purpose: wire.ChannelPurpose.DESKTOP_INPUT,
        desktopOptimizationContract: 2,
      },
    });
    h.video.push({
      channelReady: {
        purpose: wire.ChannelPurpose.DESKTOP_VIDEO,
        desktopOptimizationContract: 2,
      },
    });
    h.config(1, 2, "avc1.42E033", 256, 128);
    await until(() => h.decoders.length === 1);
    h.frame(1, 1);
    await until(() => h.decoders[0]!.chunks.length === 1);

    h.advanceClock(1000);
    h.publishPerformance();
    expect(h.samples.at(-1)?.width).toBe(0);
    expect(h.samples.at(-1)?.height).toBe(0);

    h.decoders[0]!.output(0, 256, 128);
    expect(h.samples.at(-1)?.width).toBe(256);
    expect(h.samples.at(-1)?.height).toBe(128);

    h.advanceClock(1000);
    h.publishPerformance();
    h.config(2, 2, "avc1.42E033", 512, 256);
    await until(() => h.decoders.length === 2);
    h.frame(2, 1);
    await until(() => h.decoders[1]!.chunks.length === 1);

    h.advanceClock(1000);
    h.publishPerformance();
    expect(h.samples.at(-1)?.width).toBe(256);
    expect(h.samples.at(-1)?.height).toBe(128);

    h.decoders[1]!.output(0, 512, 256);
    expect(h.samples.at(-1)?.width).toBe(512);
    expect(h.samples.at(-1)?.height).toBe(256);
  } finally {
    await h.dispose();
  }
});

test("DesktopSession reports customResolution support from VideoConfig sessionFeatures", async () => {
  const h = harness();
  try {
    h.control.push({
      channelReady: {
        purpose: wire.ChannelPurpose.DESKTOP_INPUT,
        desktopOptimizationContract: 2,
      },
    });
    h.video.push({
      channelReady: {
        purpose: wire.ChannelPurpose.DESKTOP_VIDEO,
        desktopOptimizationContract: 2,
      },
    });
    h.config(1, 2, "avc1.42E033", 1280, 800, false, 1);
    await until(() => h.modeUpdates.length === 1);
    expect(h.modeUpdates.at(-1)?.customResolution).toBe(false);

    h.config(2, 2, "avc1.42E033", 1920, 1080, false, 1 | 4);
    await until(() => h.modeUpdates.length === 2);
    expect(h.modeUpdates.at(-1)?.customResolution).toBe(true);
  } finally {
    await h.dispose();
  }
});

test("DesktopSession prefers hardware VideoDecoder and falls back when probe or configure fails", async () => {
  const preferred = harness();
  try {
    await preferred.ready();
    expect(preferred.probedConfigs).toHaveLength(1);
    expect(preferred.probedConfigs[0]!.hardwareAcceleration).toBe(
      "prefer-hardware",
    );
    expect(preferred.decoders[0]!.configured).toHaveLength(1);
    expect(preferred.decoders[0]!.configured[0]!.hardwareAcceleration).toBe(
      "prefer-hardware",
    );
  } finally {
    await preferred.dispose();
  }

  const probeFallback = harness({ rejectHardwareAcceleration: true });
  try {
    await probeFallback.ready();
    expect(probeFallback.probedConfigs).toHaveLength(2);
    expect(probeFallback.probedConfigs[0]!.hardwareAcceleration).toBe(
      "prefer-hardware",
    );
    expect(
      probeFallback.probedConfigs[1]!.hardwareAcceleration,
    ).toBeUndefined();
    expect(probeFallback.decoders[0]!.configured).toHaveLength(1);
    expect(
      probeFallback.decoders[0]!.configured[0]!.hardwareAcceleration,
    ).toBeUndefined();
    expect(probeFallback.draws).toEqual(["video"]);
  } finally {
    await probeFallback.dispose();
  }

  const configureFallback = harness({ throwOnHardwareConfigure: true });
  try {
    await configureFallback.ready();
    expect(configureFallback.probedConfigs).toHaveLength(1);
    expect(configureFallback.decoders[0]!.configured).toHaveLength(2);
    expect(
      configureFallback.decoders[0]!.configured[0]!.hardwareAcceleration,
    ).toBe("prefer-hardware");
    expect(
      configureFallback.decoders[0]!.configured[1]!.hardwareAcceleration,
    ).toBeUndefined();
    expect(configureFallback.draws).toEqual(["video"]);
  } finally {
    await configureFallback.dispose();
  }
});

test("DesktopSession stops remote audio when codec is unsupported and replays early audioConfig", async () => {
  const unsupported = harness({ audioConfigSupported: false });
  try {
    unsupported.control.push({
      channelReady: {
        purpose: wire.ChannelPurpose.DESKTOP_INPUT,
        desktopOptimizationContract: 2,
        desktopAudio: true,
      },
    });
    unsupported.video.push({
      channelReady: {
        purpose: wire.ChannelPurpose.DESKTOP_VIDEO,
        desktopOptimizationContract: 2,
      },
    });
    unsupported.config(1, 2, "avc1.42E033", 256, 128, false, 3);
    await until(() =>
      unsupported.control.sent.some((m) => m.audioControl?.enabled === true),
    );
    unsupported.control.push({
      audioConfig: {
        available: true,
        codec: "opus",
        sampleRate: 48000,
        channels: 2,
      },
    });
    await until(() => unsupported.audioStates.at(-1) === "unsupported");
    expect(
      unsupported.control.sent
        .filter((m) => m.audioControl)
        .map((m) => m.audioControl?.enabled),
    ).toEqual([true, false]);
  } finally {
    await unsupported.dispose();
  }

  const early = harness();
  try {
    early.control.push({
      channelReady: {
        purpose: wire.ChannelPurpose.DESKTOP_INPUT,
        desktopOptimizationContract: 2,
        desktopAudio: true,
      },
    });
    early.video.push({
      channelReady: {
        purpose: wire.ChannelPurpose.DESKTOP_VIDEO,
        desktopOptimizationContract: 2,
      },
    });
    // AudioConfig arrives before VideoConfig sets agentDesktopAudio.
    early.control.push({
      audioConfig: {
        available: true,
        codec: "opus",
        sampleRate: 48000,
        channels: 2,
      },
    });
    await new Promise((resolve) => setTimeout(resolve, 0));
    expect(early.audioDecoders).toHaveLength(0);
    early.config(1, 2, "avc1.42E033", 256, 128, false, 3);
    await until(() => early.audioDecoders.length === 1);
  } finally {
    await early.dispose();
  }
});
