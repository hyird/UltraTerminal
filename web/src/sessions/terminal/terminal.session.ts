import { ultraterimal } from "../../generated/session";
import {
  sessionProtocolVersion,
  type TerminalTicket,
} from "../../modules/sessions/session.types";
import type { TerminalCallbacks } from "./terminal.types";

const wire = ultraterimal.wire;
const kMaxTerminalChunkBytes = 64 * 1024;
const kMaxPendingTerminalChunks = 256;
const kMaxBufferedSocketBytes = 2 * 1024 * 1024;
const kHandshakeTimeoutMs = 15000;
const kBackpressureStallTimeoutMs = 15000;

export class TerminalSession {
  private socket: WebSocket | null = null;
  private sequence = 0;
  private receivedSequence = 0;
  private ready = false;
  private closed = false;
  private exited = false;
  private columns = 80;
  private rows = 24;
  private lastSentColumns = 0;
  private lastSentRows = 0;
  private readonly encoder = new TextEncoder();
  private handshakeTimer: ReturnType<typeof setTimeout> | undefined;
  private flushTimer: ReturnType<typeof setTimeout> | undefined;
  private backpressureSince = 0;
  private readonly outboundQueue: Uint8Array[] = [];

  constructor(
    private readonly ticket: TerminalTicket,
    private readonly callbacks: TerminalCallbacks,
    initialSize?: { columns: number; rows: number },
  ) {
    if (initialSize && initialSize.columns > 0 && initialSize.rows > 0) {
      this.columns = initialSize.columns;
      this.rows = initialSize.rows;
    }
    this.connect();
  }

  private connect(): void {
    this.callbacks.onStatus("connecting", "正在连接终端会话…");
    let socket: WebSocket;
    try {
      const url = new URL("/api/sessions/terminal", location.href);
      url.protocol = location.protocol === "https:" ? "wss:" : "ws:";
      socket = new WebSocket(url);
    } catch {
      this.fail("无法建立终端连接");
      return;
    }
    socket.binaryType = "arraybuffer";
    this.socket = socket;
    this.handshakeTimer = setTimeout(() => {
      if (!this.ready && !this.closed) {
        this.fail("终端连接握手超时");
      }
    }, kHandshakeTimeoutMs);

    socket.onopen = () => {
      if (this.closed) return;
      this.send({
        channelOpen: {
          purpose: wire.ChannelPurpose.SSH_STREAM,
          ticket: this.encoder.encode(this.ticket.channel.ticket),
        },
      });
    };

    socket.onmessage = (event: MessageEvent<unknown>) => {
      if (this.closed) return;
      if (!(event.data instanceof ArrayBuffer)) {
        this.fail("终端消息格式无效");
        return;
      }
      try {
        const message = wire.Envelope.decode(new Uint8Array(event.data));
        this.handleMessage(message);
      } catch {
        this.fail("终端数据解析失败");
      }
    };

    socket.onerror = () => {
      if (this.closed) return;
      this.fail("终端连接异常中断");
    };

    socket.onclose = (event) => {
      if (this.closed) return;
      this.ready = false;
      this.closed = true;
      clearTimeout(this.handshakeTimer);
      this.handshakeTimer = undefined;
      clearTimeout(this.flushTimer);
      this.flushTimer = undefined;
      this.backpressureSince = 0;
      this.outboundQueue.length = 0;
      this.socket = null;
      if (!this.exited) {
        this.callbacks.onStatus(
          "disconnected",
          `终端连接已断开（代码 ${event.code}）`,
        );
      }
    };
  }

  private handleMessage(message: ultraterimal.wire.Envelope): void {
    const seq =
      typeof message.sequence === "number"
        ? message.sequence
        : Number(message.sequence?.toString() ?? "0");
    const generation =
      typeof message.generation === "number"
        ? message.generation
        : Number(message.generation?.toString() ?? "0");
    const frameId =
      typeof message.frameId === "number"
        ? message.frameId
        : Number(message.frameId?.toString() ?? "0");
    const baseFrameId =
      typeof message.baseFrameId === "number"
        ? message.baseFrameId
        : Number(message.baseFrameId?.toString() ?? "0");
    if (
      message.protocolVersion !== sessionProtocolVersion ||
      message.sessionId !== this.ticket.id ||
      message.channelId !== this.ticket.channel.id ||
      !Number.isSafeInteger(seq) ||
      seq <= this.receivedSequence ||
      generation !== 0 ||
      frameId !== 0 ||
      baseFrameId !== 0
    ) {
      this.fail("终端协议绑定校验失败");
      return;
    }
    this.receivedSequence = seq;
    if (!this.ready) {
      if (
        seq !== 1 ||
        message.body !== "channelReady" ||
        !message.channelReady ||
        message.channelReady.purpose !== wire.ChannelPurpose.SSH_STREAM
      ) {
        this.fail("终端通道握手无效");
        return;
      }
      clearTimeout(this.handshakeTimer);
      this.handshakeTimer = undefined;
      this.ready = true;
      this.callbacks.onStatus("connected", "已连接");
      this.lastSentColumns = this.columns;
      this.lastSentRows = this.rows;
      this.send({
        terminalResize: {
          columns: this.columns,
          rows: this.rows,
        },
      });
      this.flushOutbound();
      return;
    }
    if (message.body === "terminalData" && message.terminalData?.data) {
      this.callbacks.onData(message.terminalData.data);
      return;
    }
    if (message.body === "terminalExit" && message.terminalExit) {
      this.exited = true;
      this.ready = false;
      const code = message.terminalExit.exitCode ?? 0;
      this.close(false);
      this.callbacks.onStatus("exited", `终端进程已退出（退出码 ${code}）`);
      this.callbacks.onExit(code);
      return;
    }
    if (message.body === "sessionError" && message.sessionError) {
      this.fail(message.sessionError.message || "终端会话发生错误");
      return;
    }
    this.fail("收到无效的终端协议消息");
  }

  private send(body: ultraterimal.wire.IEnvelope): void {
    if (
      this.closed ||
      !this.socket ||
      this.socket.readyState !== WebSocket.OPEN
    ) {
      return;
    }
    try {
      const payload = new Uint8Array(
        wire.Envelope.encode({
          ...body,
          protocolVersion: sessionProtocolVersion,
          sessionId: this.ticket.id,
          channelId: this.ticket.channel.id,
          sequence: ++this.sequence,
        }).finish(),
      );
      this.socket.send(payload);
    } catch {
      this.fail("终端数据发送失败");
    }
  }

  private fail(reason: string): void {
    if (this.closed) return;
    this.close(false);
    this.callbacks.onError(reason);
    this.callbacks.onStatus("disconnected", reason);
  }

  sendInput(data: string | Uint8Array): void {
    if (this.closed || !this.ready) return;
    const bytes = typeof data === "string" ? this.encoder.encode(data) : data;
    for (
      let offset = 0;
      offset < bytes.length;
      offset += kMaxTerminalChunkBytes
    ) {
      const slice = bytes.subarray(
        offset,
        Math.min(bytes.length, offset + kMaxTerminalChunkBytes),
      );
      if (this.outboundQueue.length >= kMaxPendingTerminalChunks) {
        this.fail("终端输入队列已满，连接已断开");
        return;
      }
      this.outboundQueue.push(slice);
    }
    this.flushOutbound();
  }

  private flushOutbound(): void {
    if (
      this.closed ||
      !this.ready ||
      !this.socket ||
      this.socket.readyState !== WebSocket.OPEN
    ) {
      return;
    }
    clearTimeout(this.flushTimer);
    this.flushTimer = undefined;
    while (this.outboundQueue.length > 0) {
      if (this.socket.bufferedAmount >= kMaxBufferedSocketBytes) {
        const now = performance.now();
        if (this.backpressureSince === 0) {
          this.backpressureSince = now;
        } else if (
          now - this.backpressureSince >=
          kBackpressureStallTimeoutMs
        ) {
          this.fail("终端发送缓冲持续阻塞，连接已断开");
          return;
        }
        this.flushTimer = setTimeout(() => this.flushOutbound(), 16);
        return;
      }
      this.backpressureSince = 0;
      const chunk = this.outboundQueue.shift();
      if (!chunk) continue;
      this.send({
        terminalData: {
          data: chunk,
        },
      });
      if (this.closed) return;
    }
    this.backpressureSince = 0;
  }

  resize(columns: number, rows: number): void {
    if (
      !Number.isInteger(columns) ||
      !Number.isInteger(rows) ||
      columns < 1 ||
      rows < 1 ||
      columns > 1000 ||
      rows > 500
    ) {
      return;
    }
    this.columns = columns;
    this.rows = rows;
    if (
      this.closed ||
      !this.ready ||
      (columns === this.lastSentColumns && rows === this.lastSentRows)
    ) {
      return;
    }
    this.lastSentColumns = columns;
    this.lastSentRows = rows;
    this.send({
      terminalResize: {
        columns,
        rows,
      },
    });
  }

  close(notify = true): void {
    if (this.closed && !this.socket) return;
    this.closed = true;
    this.ready = false;
    clearTimeout(this.handshakeTimer);
    this.handshakeTimer = undefined;
    clearTimeout(this.flushTimer);
    this.flushTimer = undefined;
    this.backpressureSince = 0;
    this.outboundQueue.length = 0;
    if (this.socket) {
      const socket = this.socket;
      this.socket = null;
      socket.onopen = null;
      socket.onmessage = null;
      socket.onerror = null;
      socket.onclose = null;
      try {
        socket.close();
      } catch {
        // Ignore close errors during teardown.
      }
    }
    if (notify && !this.exited) {
      this.callbacks.onStatus("disconnected", "终端会话已关闭");
    }
  }
}
