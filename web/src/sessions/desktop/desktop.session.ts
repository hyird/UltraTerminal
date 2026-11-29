import { ultraterimal } from "../../generated/session";
import type { DesktopTicket, DesktopPerformance } from "./desktop.types";
import { DesktopCursorController } from "./desktop_cursor.session";
import {
  DesktopMetricsTracker,
  type DesktopMetricsContext,
} from "./desktop_metrics.session";
import {
  DesktopInput,
  type VirtualModifierSnapshot,
  type VirtualModifierState,
} from "./input.session";
import {
  type DesktopViewportTransform,
  type TouchInteractionMode,
} from "./touch_gesture.protocol";
import { desktopShortcuts } from "./shortcuts.protocol";
import { DesktopOutbound } from "./outbound.session";
import { DesktopVideoContract, desktopDuration } from "./desktop.protocol";
import { DesktopAudioPlayer, type DesktopAudioState } from "./audio.session";
import { DesktopVideoDecoder } from "./video_decoder.session";
import { DesktopViewport } from "./viewport.session";
import {
  DesktopVideoDecodeTimeoutError,
  DesktopVideoMessageReservation,
  DesktopVideoReceiveChannel,
  maximumPendingVideoFrames,
  maximumVideoQueueMessages,
  videoDecodeSlotTimeoutMilliseconds,
} from "./video-queue.session";

const wire = ultraterimal.wire;
type Message = ultraterimal.wire.Envelope;
type Outbound = ultraterimal.wire.IEnvelope;
interface Channel {
  socket: WebSocket;
  id: string;
  purpose: 2 | 3;
  ready: boolean;
  received: number;
  sent: number;
  receive: DesktopVideoReceiveChannel;
}
function integer(raw: number | { toString(): string }, minimum = 0): number {
  const value = typeof raw === "number" ? raw : Number(raw.toString());
  if (!Number.isSafeInteger(value) || value < minimum)
    throw new Error("桌面消息计数无效");
  return value;
}

export class DesktopSession {
  private channels: Channel[] = [];
  private writers = new Map<Channel, DesktopOutbound<Outbound>>();
  private stopped = false;
  private input: DesktopInput | null = null;
  private readonly videoDecoder = new DesktopVideoDecoder();
  private generation = 0;
  private frame = 0;
  private displayedContentFrame = 0;
  private readonly continuousReadiness = new Set<number>();
  private videoChannel: DesktopVideoReceiveChannel | null = null;
  private deadline: ReturnType<typeof setTimeout> | undefined;
  private livenessDeadline: ReturnType<typeof setTimeout> | undefined;
  private readonly source = { width: 0, height: 0 };
  private readonly cursorController: DesktopCursorController;
  private readonly viewport: DesktopViewport;
  private readonly metrics = new DesktopMetricsTracker();
  private context: CanvasRenderingContext2D;
  private visibility = new AbortController();
  private displayedFrame = 0;
  private observedFrame = 0;
  private visible = true;
  private lastProbeNonce = 0;
  private lastAcceptedResponseNonce = 0;
  private hasDisplayedFrame = false;
  private readonly optimization = new DesktopVideoContract();
  private optimizationV2 = false;
  private readonly videoGenerations = new Map<
    number,
    {
      frame: number;
      content: number;
      continuous: boolean;
      timestamp: number;
    }
  >();
  private browserTiming: ultraterimal.wire.IDesktopBrowserTiming | undefined;
  private capabilitiesAccepted = false;
  private readonly audio: DesktopAudioPlayer;
  private audioMuted: boolean;
  private serverDesktopAudio = false;
  private agentDesktopAudio = false;
  private agentTextInput = false;
  private lastSentAudioEnabled: boolean | null = null;
  private touchMode: TouchInteractionMode = "trackpad";
  private canvasLocked = false;
  private shouldPreserveFocus: () => boolean = () => false;
  private onDragHoldChange: (
    active: boolean,
    clientX?: number,
    clientY?: number,
  ) => void = () => {};
  private onStickyModifiersChange: (
    modifiers: VirtualModifierSnapshot,
  ) => void = () => {};
  private onTextInputCapability: (supported: boolean) => void = () => {};

  constructor(
    private ticket: DesktopTicket,
    private canvas: HTMLCanvasElement,
    private status: (message: string) => void,
    private ended: (hadFrame: boolean, retryable: boolean) => void,
    private displayModes: (
      modes: { width: number; height: number }[],
      customResolution?: boolean,
    ) => void = () => {},
    private bitrate: (bitsPerSecond: number) => void = () => {},
    private performanceSample: (sample: DesktopPerformance) => void = () => {},
    initialMuted = false,
    audioState: (state: DesktopAudioState) => void = () => {},
  ) {
    this.audioMuted = initialMuted;
    this.audio = new DesktopAudioPlayer(initialMuted, audioState);
    const context = canvas.getContext("2d", {
      alpha: false,
      // Keep whole-frame presentation in the compositor's normal paint cycle.
      // A desynchronized canvas can tear across scrolling desktop content.
      desynchronized: false,
    });
    if (!context || !globalThis.VideoDecoder)
      throw new Error(
        "当前浏览器不支持桌面视频解码，请使用新版 Chrome 或 Edge",
      );
    this.context = context;
    this.cursorController = new DesktopCursorController(
      canvas,
      this.source,
      ticket.writeControl,
    );
    this.viewport = new DesktopViewport(
      canvas,
      this.source,
      () => this.cursorController.updateLocal(this.stopped),
      status,
      (scale) => this.cursorController.setViewportScale(scale),
    );
    try {
      this.viewport.observe(this.visibility.signal);
      this.deadline = setTimeout(() => this.fail("桌面首帧超时", true), 60000);
      document.addEventListener(
        "visibilitychange",
        () => {
          this.metrics.clearGaps();
          this.syncAudioControl();
          this.reportDisplay();
        },
        {
          signal: this.visibility.signal,
        },
      );
      for (const grant of ticket.channels) {
        const url = new URL(
          grant.purpose === 2 ? "/api/desktop/control" : "/api/desktop/video",
          location.href,
        );
        url.protocol = url.protocol === "http:" ? "ws:" : "wss:";
        const socket = new WebSocket(url);
        const channel: Channel = {
          socket,
          id: grant.id,
          purpose: grant.purpose,
          ready: false,
          received: 0,
          sent: 0,
          receive: new DesktopVideoReceiveChannel(grant.purpose === 3),
        };
        if (grant.purpose === 3) this.videoChannel = channel.receive;
        this.channels.push(channel);
        socket.binaryType = "arraybuffer";
        socket.onopen = () =>
          this.send(channel, {
            channelOpen: {
              purpose: grant.purpose,
              ticket: new TextEncoder().encode(grant.ticket),
            },
          });
        socket.onmessage = (event: MessageEvent<unknown>) => {
          const receivedAt = performance.now();
          const data = event.data;
          if (!(data instanceof ArrayBuffer)) {
            this.fail("桌面消息格式无效");
            return;
          }
          let probedConfiguration: Message | undefined;
          if (
            !channel.receive.enqueue(
              data,
              async (reservation) => {
                if (this.stopped) return;
                await this.receive(
                  channel,
                  probedConfiguration ??
                    wire.Envelope.decode(new Uint8Array(data)),
                  reservation,
                  receivedAt,
                );
              },
              (error) =>
                this.fail(
                  error instanceof DesktopVideoDecodeTimeoutError
                    ? "视频解码等待超时，会话已结束"
                    : "桌面数据或解码异常，会话已结束",
                ),
              () => {
                if (
                  channel.purpose !== 3 ||
                  channel.receive.decodeWaiterCount === 0
                )
                  return;
                try {
                  const candidate = wire.Envelope.decode(new Uint8Array(data));
                  if (candidate.body !== "videoConfig") return;
                  const candidateGeneration = integer(candidate.generation, 1);
                  if (candidateGeneration <= this.generation) return;
                  probedConfiguration = candidate;
                  channel.receive.announceVideoGeneration(
                    candidateGeneration,
                    this.generation,
                  );
                } catch {
                  // The serialized receive path reports malformed messages.
                }
              },
            )
          )
            this.fail("桌面接收队列超出限制");
        };
        socket.onerror = () => this.fail("桌面连接失败", true);
        socket.onclose = (event) =>
          this.fail(
            `桌面连接已断开（通道 ${channel.purpose}，代码 ${event.code}）`,
            true,
          );
      }
    } catch (error) {
      this.stop();
      throw error;
    }
  }

  private send(channel: Channel, body: Outbound): void {
    if (this.stopped) return;
    let writer = this.writers.get(channel);
    if (!writer) {
      writer = new DesktopOutbound(
        channel.socket,
        (message) =>
          new Uint8Array(
            wire.Envelope.encode({
              ...message,
              protocolVersion: 1,
              sessionId: this.ticket.id,
              channelId: channel.id,
              sequence: integer(++channel.sent, 1),
            }).finish(),
          ),
        (reason) => this.fail(`桌面发送拥塞或连接已断开（${reason}）`, true),
      );
      this.writers.set(channel, writer);
    }
    writer.send(
      body,
      body.qualityFeedback
        ? "feedback"
        : body.inputEvent?.kind === wire.InputEvent.Kind.POINTER_MOVE
          ? "pointer"
          : "",
      !!body.inputEvent,
    );
  }
  private readyControlChannel(): Channel | undefined {
    return this.channels.find((entry) => entry.purpose === 2 && entry.ready);
  }
  private canSendResize(): boolean {
    return (
      !this.stopped &&
      this.ticket.writeControl &&
      !!this.generation &&
      !!this.readyControlChannel()
    );
  }
  private sendResize(requestId: number, width: number, height: number): void {
    const channel = this.readyControlChannel();
    if (channel) {
      this.send(channel, { desktopResize: { requestId, width, height } });
    }
  }
  resize(width: number, height: number): void {
    if (this.stopped || !this.ticket.writeControl) return;
    this.viewport.requestResize(
      width,
      height,
      () => this.canSendResize(),
      (requestId, w, h) => this.sendResize(requestId, w, h),
    );
  }
  private flushQueuedResize(): void {
    this.viewport.flushQueued(
      () => this.canSendResize(),
      (requestId, w, h) => this.sendResize(requestId, w, h),
    );
  }
  get supportsTextInput(): boolean {
    return this.agentTextInput;
  }
  setTouchMode(mode: TouchInteractionMode): void {
    this.touchMode = mode;
    this.input?.setTouchMode(mode);
  }
  setCanvasLocked(locked: boolean): void {
    this.canvasLocked = locked;
    this.input?.setCanvasLocked(locked);
  }
  resetViewport(): void {
    this.viewport.resetTransform();
  }
  setViewportUiListener(
    listener: (transform: DesktopViewportTransform) => void,
  ): void {
    this.viewport.setTransformListener(listener);
  }
  setDragHoldListener(
    listener: (active: boolean, clientX?: number, clientY?: number) => void,
  ): void {
    this.onDragHoldChange = listener;
  }
  setStickyModifiersListener(
    listener: (modifiers: VirtualModifierSnapshot) => void,
  ): void {
    this.onStickyModifiersChange = listener;
  }
  setTextInputCapabilityListener(listener: (supported: boolean) => void): void {
    this.onTextInputCapability = listener;
    listener(this.agentTextInput);
  }
  setFocusPreserver(preserver: () => boolean): void {
    this.shouldPreserveFocus = preserver;
  }
  setVirtualModifier(codeName: string, state: VirtualModifierState): void {
    this.input?.setVirtualModifier(codeName, state);
  }
  tapVirtualKey(codeName: string): boolean {
    return !!this.input?.tapVirtualKey(codeName);
  }
  sendText(text: string): boolean {
    return !!this.input?.sendText(text, this.agentTextInput);
  }
  shortcut(id: string): boolean {
    if (this.stopped || !this.visible || !this.ticket.writeControl)
      return false;
    const shortcut = desktopShortcuts.find((item) => item.id === id);
    if (!shortcut) return false;
    return shortcut.id === "secure-attention"
      ? !!this.input?.secureAttention()
      : !!this.input?.shortcut(shortcut.keys);
  }
  setAudioMuted(muted: boolean): void {
    if (this.stopped) return;
    this.audioMuted = muted;
    this.audio.setMuted(muted);
    this.syncAudioControl();
  }
  unlockAudio(): void {
    if (this.stopped) return;
    void this.audio.unlock();
  }
  private syncAudioControl(): void {
    if (this.stopped || !this.serverDesktopAudio || !this.agentDesktopAudio)
      return;
    this.audio.setSupported();
    if (!this.audio.isSupported) return;
    const active = !this.audioMuted && this.visible && !document.hidden;
    if (!this.audioMuted) {
      this.audio.setMuted(!active);
    }
    const channel = this.channels.find(
      (entry) => entry.purpose === 2 && entry.ready,
    );
    if (!channel) return;
    if (this.lastSentAudioEnabled === active) return;
    this.lastSentAudioEnabled = active;
    this.send(channel, { audioControl: { enabled: active } });
  }
  setVisible(visible: boolean): void {
    if (this.stopped || this.visible === visible) return;
    this.visible = visible;
    this.metrics.clearGaps();
    if (!visible) {
      this.input?.release();
    } else {
      this.viewport.sizeDesktop();
      this.cursorController.updateLocal(this.stopped);
    }
    this.syncAudioControl();
    this.reportDisplay();
  }
  private reportDisplay(
    renderReport?: ultraterimal.wire.IVisibleFrameTiming,
  ): void {
    if (this.stopped || !this.displayedFrame) return;
    const channel = this.channels.find(
      (entry) => entry.purpose === 2 && entry.ready,
    );
    if (channel)
      this.send(channel, {
        qualityFeedback: {
          displayedGeneration: this.generation,
          displayedFrame: this.displayedFrame,
          decodeMicroseconds: this.metrics.lastDecodeMicroseconds,
          queueDepth:
            this.videoDecoder.pendingCount +
            (this.videoChannel?.budget.queuedMessageCount ?? 0),
          background: document.hidden || !this.visible,
          maximumPendingVideoFrames,
          ...(renderReport ? { visibleFrameTiming: renderReport } : {}),
          ...(this.optimizationV2 && this.browserTiming
            ? { browserTiming: this.browserTiming }
            : {}),
        },
      });
  }
  private reportCapabilities(): void {
    const channel = this.channels.find(
      (entry) => entry.purpose === 2 && entry.ready,
    );
    if (this.stopped || !channel || !this.capabilitiesAccepted) return;
    const contract = this.optimization.request();
    this.send(channel, {
      desktopVideoCapabilities: {
        desktopOptimizationContract: contract,
        continuousFrames: contract === 2 && this.continuousReadiness.size === 2,
      },
    });
  }
  private failDecode(timedOut = false): void {
    this.videoDecoder.clearFirstFrameTimeout();
    this.fail(timedOut ? "视频解码首帧超时" : "视频解码失败", timedOut);
  }
  private observeCanvasFrame(): void {
    this.metrics.observeCanvasFrame(
      this.stopped,
      this.visible,
      this.generation,
      () => ({
        stopped: this.stopped,
        visible: this.visible,
        generation: this.generation,
        displayedFrame: this.displayedFrame,
        observedFrame: this.observedFrame,
      }),
      (frame) => {
        this.observedFrame = frame;
      },
    );
  }
  private async receive(
    channel: Channel,
    message: Message,
    reservation: DesktopVideoMessageReservation,
    receivedAt: number,
  ): Promise<void> {
    const sequence = integer(message.sequence);
    const generationId = integer(message.generation);
    const frameId = integer(message.frameId);
    const baseFrameId = integer(message.baseFrameId);
    if (
      message.protocolVersion !== 1 ||
      message.sessionId !== this.ticket.id ||
      message.channelId !== channel.id ||
      integer(sequence, 1) <= channel.received
    )
      throw new Error("Desktop binding mismatch");
    channel.received = sequence;
    if (!channel.ready) {
      if (
        sequence !== 1 ||
        message.body !== "channelReady" ||
        message.channelReady?.purpose !== channel.purpose ||
        generationId ||
        frameId ||
        baseFrameId
      )
        throw new Error("Desktop not ready");
      channel.ready = true;
      this.optimization.ready(
        channel.purpose,
        message.channelReady?.desktopOptimizationContract ?? 0,
      );
      if (message.channelReady.continuousFrames)
        this.continuousReadiness.add(channel.purpose);
      else this.continuousReadiness.delete(channel.purpose);
      this.reportCapabilities();
      if (this.channels.every((entry) => entry.ready) && !this.generation)
        this.status("通道已配对，等待远端采集与视频首帧…");
      if (channel.purpose === 2) {
        this.serverDesktopAudio = !!message.channelReady.desktopAudio;
        this.syncAudioControl();
        // The video socket may display a frame before this input socket pairs.
        // Never advertise writable input while its ordered channel is absent.
        this.reportDisplay();
        if (this.stopped) return;
        this.completeStartup();
        if (this.generation) {
          this.flushQueuedResize();
        }
        if (this.displayedFrame) {
          this.bindInput();
          if (this.input || !this.ticket.writeControl)
            this.status(
              `${this.source.width} × ${this.source.height} · ${this.ticket.writeControl ? "可控制" : "只读连接"}`,
            );
        }
      }
      return;
    }
    const retired =
      generationId < this.generation ||
      channel.receive.isRetiredGeneration(generationId, this.generation);
    const videoGeneration = this.videoGenerations.get(generationId);
    if (channel.purpose === 2) {
      if (message.body === "desktopProbe" && message.desktopProbe) {
        const probe = wire.DesktopProbe.create(message.desktopProbe);
        const nonce = integer(probe.nonce, 1);
        const acceptedResponseNonce = integer(probe.acceptedResponseNonce);
        if (
          nonce > 0xffffffff ||
          nonce <= this.lastProbeNonce ||
          acceptedResponseNonce >= nonce ||
          acceptedResponseNonce < this.lastAcceptedResponseNonce ||
          generationId ||
          frameId ||
          baseFrameId
        )
          throw new Error("Invalid desktop liveness probe");
        this.lastProbeNonce = nonce;
        this.lastAcceptedResponseNonce = acceptedResponseNonce;
        // Older workers may ask us to release held state. Slow probes never disable input.
        if (probe.resetInput) this.input?.release();
        if (this.stopped) return;
        this.armLivenessDeadline();
        this.send(channel, { desktopProbe: { nonce } });
        return;
      }
      if (
        message.body === "desktopResizeResult" &&
        message.desktopResizeResult
      ) {
        const result = wire.DesktopResizeResult.create(
          message.desktopResizeResult,
        );
        const requestId = integer(result.requestId, 1);
        if (
          generationId ||
          frameId ||
          baseFrameId ||
          !this.viewport.handleResizeResult(
            requestId,
            !!result.applied,
            () => this.canSendResize(),
            (nextId, w, h) => this.sendResize(nextId, w, h),
          )
        )
          throw new Error("Invalid resize result");
        return;
      }
      if (
        message.body === "desktopSecureAttentionResult" &&
        message.desktopSecureAttentionResult
      ) {
        if (generationId || frameId || baseFrameId)
          throw new Error("Invalid secure attention result");
        const error = message.desktopSecureAttentionResult.win32Error ?? 0;
        this.status(
          error === 0
            ? "Ctrl+Alt+Del 已发送"
            : error === 1260
              ? "Windows 策略禁止发送 Ctrl+Alt+Del"
              : error === 1237
                ? "操作过于频繁，请稍后再试"
                : `Ctrl+Alt+Del 发送失败（${error}）`,
        );
        return;
      }
      if (message.body === "audioConfig" && message.audioConfig) {
        if (generationId || frameId || baseFrameId)
          throw new Error("Invalid audio config");
        const audioConfig = wire.AudioConfig.create(message.audioConfig);
        if (
          audioConfig.available &&
          (audioConfig.codec !== "opus" ||
            audioConfig.sampleRate !== 48000 ||
            audioConfig.channels < 1 ||
            audioConfig.channels > 2)
        )
          throw new Error("Unsupported audio config");
        void this.audio.configure({
          available: audioConfig.available,
          codec: audioConfig.codec,
          sampleRate: audioConfig.sampleRate,
          channels: audioConfig.channels,
        });
        return;
      }
      if (message.body === "audioFrame" && message.audioFrame) {
        if (generationId || frameId || baseFrameId)
          throw new Error("Invalid audio frame");
        const audioFrame = wire.AudioFrame.create(message.audioFrame);
        if (!audioFrame.data.length) throw new Error("Empty audio frame");
        this.audio.decodeFrame(
          new Uint8Array(audioFrame.data),
          integer(audioFrame.timestampMicroseconds),
        );
        return;
      }
      if (message.body !== "cursorUpdate" || !message.cursorUpdate)
        throw new Error("Invalid cursor channel");
      const cursor = wire.CursorUpdate.create(message.cursorUpdate);
      this.cursorController.applyUpdate(cursor, this.stopped, integer);
      return;
    }
    if (message.body === "videoConfig" && message.videoConfig) {
      const video = wire.VideoConfig.create(message.videoConfig);
      this.capabilitiesAccepted = video.desktopOptimizationContract === 2;
      const sessionFeatures = integer(video.sessionCapabilities?.features ?? 0);
      this.agentDesktopAudio = (sessionFeatures & 2) !== 0;
      const customResolution = (sessionFeatures & 4) !== 0;
      this.agentTextInput = (sessionFeatures & 8) !== 0;
      this.onTextInputCapability(this.agentTextInput);
      this.syncAudioControl();
      const modes = video.displayModes.map((mode) =>
        wire.DisplayMode.create(mode),
      );
      if (
        modes.length > 128 ||
        modes.some(
          (mode) =>
            !Number.isInteger(mode.width) ||
            !Number.isInteger(mode.height) ||
            mode.width < 16 ||
            mode.height < 16 ||
            mode.width > 4096 ||
            mode.height > 2160 ||
            mode.width % 2 ||
            mode.height % 2,
        )
      )
        throw new Error("Invalid display modes");
      this.displayModes(
        modes.map((mode) => ({
          width: mode.width,
          height: mode.height,
        })),
        customResolution,
      );
      if (
        integer(generationId, 1) <= this.generation ||
        frameId ||
        baseFrameId ||
        integer(video.width, 1) > 16384 ||
        integer(video.height, 1) > 16384 ||
        video.width * video.height > 33554432 ||
        !/^avc1\.[0-9a-f]{6}$/i.test(video.codec)
      )
        throw new Error("Invalid video configuration");
      // A new configuration confirms that the Agent retired the old input
      // adapter (and released its held state). Drop only unsent old-generation
      // input; already submitted bytes are filtered by the Agent's binding.
      const discardRetiredInput = () => {
        for (const writer of this.writers.values()) {
          writer.discardObsolete(
            (body) =>
              !!body.inputEvent && integer(body.generation ?? 0) < generationId,
          );
        }
      };
      discardRetiredInput();
      this.optimizationV2 = this.optimization.configure(
        video.desktopOptimizationContract,
      );
      this.videoGenerations.set(generationId, {
        frame: 0,
        content: 0,
        continuous:
          this.optimizationV2 &&
          video.continuousFrames &&
          this.continuousReadiness.size === 2,
        timestamp: -1,
      });
      if (this.videoGenerations.size > maximumVideoQueueMessages + 1) {
        const oldest = this.videoGenerations.keys().next().value;
        if (oldest !== undefined) this.videoGenerations.delete(oldest);
      }
      this.browserTiming = undefined;
      this.reportCapabilities();
      channel.receive.beginVideoGeneration(generationId);
      this.videoDecoder.reset();
      this.input?.dispose();
      if (this.stopped) return;
      // dispose() may enqueue a release tagged with that same retired binding.
      discardRetiredInput();
      this.input = null;
      this.metrics.resetGeneration();
      this.generation = generationId;
      this.flushQueuedResize();
      this.displayedFrame = this.observedFrame = 0;
      this.frame = 0;
      this.displayedContentFrame = 0;
      this.viewport.applySourceDimensions(
        video.width,
        video.height,
        this.hasDisplayedFrame,
      );
      this.status("已收到视频配置，等待检查解码支持…");
      const probeResult = await this.videoDecoder.configureForGeneration({
        generation: generationId,
        codec: video.codec,
        width: video.width,
        height: video.height,
        isCurrent: () =>
          !this.stopped &&
          generationId === this.generation &&
          !channel.receive.isRetiredGeneration(generationId, this.generation),
        onError: (generation) => {
          if (generation === this.generation) this.failDecode();
        },
        onOutput: (frame, generation) =>
          this.handleDecodedFrame(frame, generation),
      });
      if (
        probeResult === "aborted" ||
        this.stopped ||
        generationId !== this.generation ||
        channel.receive.isRetiredGeneration(generationId, this.generation)
      )
        return;
      if (probeResult === "timeout") {
        channel.receive.completeVideoGeneration(generationId);
        this.failDecode(true);
        return;
      }
      if (probeResult === "unsupported") {
        channel.receive.completeVideoGeneration(generationId);
        this.failDecode();
        return;
      }
      this.status("已收到视频配置，等待解码首帧…");
      channel.receive.completeVideoGeneration(generationId);
      return;
    }
    const image = message.videoFrame
      ? wire.VideoFrame.create(message.videoFrame)
      : null;
    if (
      message.body !== "videoFrame" ||
      !image ||
      !videoGeneration ||
      (generationId !== this.generation &&
        !channel.receive.isRetiredGeneration(generationId, this.generation)) ||
      (!retired && !this.videoDecoder.hasDecoder) ||
      integer(frameId, 1) <= videoGeneration.frame ||
      (image.repeated
        ? !videoGeneration.continuous ||
          !videoGeneration.content ||
          baseFrameId !== videoGeneration.content
        : !!baseFrameId) ||
      (!videoGeneration.frame && !image.keyFrame) ||
      integer(image.timestampMicroseconds) <= videoGeneration.timestamp ||
      !image.data.length
    )
      throw new Error("Invalid video frame");
    // Remember validated wire baselines even if slot admission is interrupted.
    videoGeneration.frame = frameId;
    if (!image.repeated) videoGeneration.content = frameId;
    videoGeneration.timestamp = integer(image.timestampMicroseconds);
    if (retired) return;
    if (!this.videoDecoder.hasDecoder)
      throw new Error("Desktop decoder unavailable");
    const timestamp = integer(image.timestampMicroseconds);
    const generation = this.generation;
    this.metrics.recordVideoBytes(image.data.length, () =>
      this.publishBitrate(),
    );
    const submitted = await channel.receive.submitFrame(
      reservation,
      timestamp,
      image.data.length,
      videoDecodeSlotTimeoutMilliseconds,
      () =>
        !this.stopped &&
        this.generation === generation &&
        this.videoDecoder.canAccept(generation) &&
        !channel.receive.isReconfiguring,
      (lease) => {
        this.frame = frameId;
        this.videoDecoder.decodeFrame({
          generation,
          timestamp,
          keyFrame: image.keyFrame,
          data: image.data,
          makeEntry: (started, decodeStarted) => ({
            id: frameId,
            content: videoGeneration.content,
            repeated: image.repeated,
            started,
            decodeStarted,
            receiveQueueMicroseconds: desktopDuration(
              decodeStarted - receivedAt,
            ),
            lease,
          }),
          armFirstFrameTimeout: !this.displayedFrame,
          onFirstFrameTimeout: () => {
            if (
              !this.stopped &&
              generation === this.generation &&
              !this.displayedFrame
            )
              this.failDecode(true);
          },
          onDecodeError: () => {
            this.videoChannel?.finishFrame(timestamp, lease);
            this.failDecode();
          },
        });
      },
    );
    if (submitted === "cancelled") {
      if (
        this.stopped ||
        channel.receive.isRetiredGeneration(generationId, generation) ||
        generation !== this.generation
      )
        return;
      throw new Error("Video decode admission was cancelled unexpectedly");
    }
  }
  private handleDecodedFrame(frame: VideoFrame, generation: number): void {
    const outputAt = performance.now();
    try {
      if (this.stopped || generation !== this.generation) return;
      const pending = this.videoDecoder.getPending(frame.timestamp);
      if (
        !pending ||
        frame.displayWidth !== this.source.width ||
        frame.displayHeight !== this.source.height ||
        !this.videoChannel?.finishFrame(frame.timestamp, pending.lease)
      )
        throw new Error("Unexpected decoded frame");
      this.videoDecoder.deletePending(frame.timestamp);
      const submitStarted = performance.now();
      let canvasResized = false;
      if (pending.repeated) {
        if (this.displayedContentFrame !== pending.content)
          throw new Error("Repeated video lost its content baseline");
      } else {
        if (
          this.canvas.width !== frame.displayWidth ||
          this.canvas.height !== frame.displayHeight
        ) {
          this.canvas.width = frame.displayWidth;
          this.canvas.height = frame.displayHeight;
          canvasResized = true;
        }
        this.context.drawImage(frame, 0, 0);
        if (canvasResized) {
          this.viewport.sizeDesktop();
          this.cursorController.updateLocal(this.stopped);
        }
      }
      const canvasSubmitMicroseconds = desktopDuration(
        performance.now() - submitStarted,
      );
      this.browserTiming = {
        receiveQueueMicroseconds: pending.receiveQueueMicroseconds,
        decodeMicroseconds: desktopDuration(outputAt - pending.decodeStarted),
        canvasSubmitMicroseconds,
      };
      this.canvas.dataset.frame = String(pending.id);
      this.canvas.dataset.generation = String(generation);
      const firstDisplay = !this.displayedFrame;
      this.displayedFrame = pending.id;
      this.displayedContentFrame = pending.content;
      this.hasDisplayedFrame = true;

      if (firstDisplay) {
        this.videoDecoder.clearFirstFrameTimeout();
        this.completeStartup();
        this.bindInput();
        const state =
          this.deadline !== undefined
            ? "等待控制通道"
            : this.ticket.writeControl
              ? this.input
                ? "可控制"
                : "等待输入恢复"
              : "只读连接";
        this.status(
          `${frame.displayWidth} × ${frame.displayHeight} · ${state}`,
        );
      }
      this.metrics.recordDecoded(
        pending.started,
        firstDisplay,
        canvasResized,
        this.metricsSnapshot(),
        () => this.publishBitrate(),
        this.performanceSample,
      );
      this.reportDisplay();
      if (!document.hidden && this.visible) this.observeCanvasFrame();
    } catch {
      this.fail("桌面显示异常");
    } finally {
      // A retired decoder may reuse a timestamp from the new generation.
      // Its callback must never release the new decoder's slot.
      if (generation === this.generation)
        this.videoDecoder.getPending(frame.timestamp)?.lease.release();
      frame.close();
    }
  }
  private metricsSnapshot(): DesktopMetricsContext {
    return {
      stopped: this.stopped,
      visible: this.visible,
      generation: this.generation,
      displayedFrame: this.displayedFrame,
      observedFrame: this.observedFrame,
      pendingFrames: this.videoDecoder.pendingCount,
      bufferedBytes: this.channels.reduce(
        (sum, channel) => sum + channel.socket.bufferedAmount,
        0,
      ),
      receivedQueueBytes: this.channels.reduce(
        (sum, channel) => sum + channel.receive.budget.queuedMessageBytes,
        0,
      ),
      width: this.hasDisplayedFrame ? this.canvas.width : 0,
      height: this.hasDisplayedFrame ? this.canvas.height : 0,
      codec: this.videoDecoder.codec,
    };
  }
  private publishBitrate(): void {
    this.metrics.publishBitrate(
      this.metricsSnapshot(),
      this.bitrate,
      this.performanceSample,
      (timing) => this.reportDisplay(timing),
      () => this.publishBitrate(),
    );
  }
  setScaleMode(mode: "native" | "fit"): void {
    this.viewport.setScaleMode(mode);
  }
  private completeStartup(): void {
    if (
      this.stopped ||
      this.deadline === undefined ||
      !this.displayedFrame ||
      !this.channels.some((entry) => entry.purpose === 2 && entry.ready)
    )
      return;
    clearTimeout(this.deadline);
    this.deadline = undefined;
    if (!this.lastProbeNonce) {
      this.armLivenessDeadline();
    }
  }
  private bindInput(): void {
    if (
      this.stopped ||
      !this.ticket.writeControl ||
      !this.displayedFrame ||
      this.input
    )
      return;
    const channel = this.channels.find(
      (entry) => entry.purpose === 2 && entry.ready,
    );
    if (!channel) return;
    // Capture this binding, not the later generation when a congested writer flushes.
    const generation = this.generation;
    this.input = new DesktopInput(
      this.canvas,
      (event) => {
        this.send(channel, { generation, inputEvent: event });
      },
      this.source,
      () => channel.socket.bufferedAmount > 2048,
      {
        cursor: {
          getPosition: () => this.cursorController.getTouchCursorPosition(),
          setPosition: (x, y) =>
            this.cursorController.setTouchCursorPosition(x, y),
          setVisible: (visible) =>
            this.cursorController.setTouchCursorVisible(visible),
        },
        touchMode: this.touchMode,
        canvasLocked: this.canvasLocked,
        getViewportTransform: () => this.viewport.getTransform(),
        setViewportTransform: (next) => this.viewport.applyTransform(next),
        getViewportMetrics: () => this.viewport.getMetrics(),
        shouldPreserveFocus: () => this.shouldPreserveFocus(),
        onDragHoldChange: (active, clientX, clientY) =>
          this.onDragHoldChange(active, clientX, clientY),
        onStickyModifiersChange: (modifiers) =>
          this.onStickyModifiersChange(modifiers),
      },
    );
  }
  private armLivenessDeadline(): void {
    if (this.stopped) return;
    clearTimeout(this.livenessDeadline);
    this.livenessDeadline = setTimeout(
      () => this.fail("远控存活确认超时", true),
      60000,
    );
  }
  private fail(message: string, retryable = false): void {
    if (this.stopped) return;
    console.warn("Desktop session ended", {
      session: this.ticket.id,
      reason: message,
      generation: this.generation,
      codec: this.videoDecoder.codec,
      pendingDecodeFrames: this.videoDecoder.pendingCount,
      channels: this.channels.map((channel) => ({
        purpose: channel.purpose,
        ready: channel.ready,
        bufferedBytes: channel.socket.bufferedAmount,
        queuedMessages: channel.receive.budget.queuedMessageCount,
        queuedBytes: channel.receive.budget.queuedMessageBytes,
        pendingVideoFrames: channel.receive.budget.pendingFrameCount,
        pendingVideoBytes: channel.receive.budget.pendingFrameBytes,
      })),
    });
    const hadFrame = this.metrics.firstFrame !== null;
    const phase = hadFrame
      ? ""
      : !this.channels.every((channel) => channel.ready)
        ? "（通道配对阶段）"
        : !this.generation
          ? "（远端首帧生成阶段）"
          : !this.videoDecoder.hasDecoder
            ? "（解码能力检查阶段）"
            : "（首帧接收/解码阶段）";
    this.stop();
    this.status(message + phase);
    this.ended(hadFrame, retryable);
  }
  stop(): void {
    if (this.stopped) return;
    this.stopped = true;
    this.audio.stop();
    this.videoGenerations.clear();

    for (const writer of this.writers.values()) writer.stop();
    this.writers.clear();
    this.input?.dispose();
    this.input = null;
    this.viewport.dispose();
    this.visibility.abort();
    this.metrics.clear();
    clearTimeout(this.deadline);
    clearTimeout(this.livenessDeadline);
    this.livenessDeadline = undefined;
    for (const { socket, receive } of this.channels) {
      receive.close();
      socket.onopen = socket.onmessage = socket.onerror = socket.onclose = null;
      socket.close();
    }
    this.videoDecoder.dispose();
    this.context.clearRect(0, 0, this.canvas.width, this.canvas.height);
    this.cursorController.clear();
  }
}
