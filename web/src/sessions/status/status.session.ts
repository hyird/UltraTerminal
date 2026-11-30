import { authEvents, record } from "../../lib/http";

export class StatusSession {
  private socket: WebSocket | undefined;
  private retry: ReturnType<typeof setTimeout> | undefined;
  private heartbeat: ReturnType<typeof setTimeout> | undefined;
  private stopped = false;
  private failures = 0;
  private readonly expired = () => this.close();
  constructor(
    private readonly update: (event: Record<string, unknown>) => void,
    private readonly failed: (message: string) => void,
    private readonly scope: "personal" | "administration" = "personal",
  ) {
    authEvents.addEventListener("expired", this.expired);
    this.connect();
  }
  private detachSocket(socket: WebSocket | undefined): void {
    if (!socket) return;
    socket.onopen = null;
    socket.onmessage = null;
    socket.onclose = null;
    try {
      socket.close();
    } catch {
      // Ignore socket close failures during teardown or reconnect.
    }
  }
  private reconnectSocket(socket: WebSocket): void {
    if (this.stopped || this.socket !== socket) return;
    this.socket = undefined;
    clearTimeout(this.heartbeat);
    this.heartbeat = undefined;
    this.detachSocket(socket);
    this.scheduleRetry();
  }
  private connect() {
    if (this.stopped) return;
    clearTimeout(this.retry);
    this.retry = undefined;
    if (this.socket) {
      this.detachSocket(this.socket);
      this.socket = undefined;
    }
    let socket: WebSocket;
    try {
      socket = new WebSocket(
        `${location.protocol === "https:" ? "wss:" : "ws:"}//${location.host}/api/events${this.scope === "administration" ? "?scope=administration" : ""}`,
      );
    } catch {
      this.scheduleRetry();
      return;
    }
    this.socket = socket;
    const heartbeat = () => {
      clearTimeout(this.heartbeat);
      this.heartbeat = setTimeout(() => this.reconnectSocket(socket), 45000);
    };
    heartbeat();
    socket.onopen = heartbeat;
    socket.onmessage = (message: MessageEvent<unknown>) => {
      if (this.stopped || this.socket !== socket) return;
      let event: Record<string, unknown>;
      try {
        if (typeof message.data !== "string" || message.data.length > 1048576)
          throw new Error("状态消息格式错误");
        event = record(JSON.parse(message.data));
      } catch {
        this.failed("状态消息格式错误，请重新加载页面");
        this.close();
        return;
      }
      if (event.type === "ping") {
        this.failures = 0;
        heartbeat();
        try {
          socket.send('{"type":"pong"}');
        } catch {
          this.reconnectSocket(socket);
        }
        return;
      }
      this.failures = 0;
      heartbeat();
      try {
        this.update(event);
      } catch {
        this.failed("状态数据处理异常，请刷新页面");
      }
    };
    socket.onclose = () => {
      if (this.socket !== socket) return;
      this.socket = undefined;
      clearTimeout(this.heartbeat);
      this.heartbeat = undefined;
      if (this.stopped) return;
      this.scheduleRetry();
    };
  }
  private scheduleRetry() {
    if (this.stopped) return;
    clearTimeout(this.retry);
    this.failures = Math.min(this.failures + 1, 6);
    this.failed("状态连接已断开，正在自动重连…");
    this.retry = setTimeout(
      () => this.connect(),
      Math.min(30000, 1000 * 2 ** (this.failures - 1)),
    );
  }
  close() {
    this.stopped = true;
    authEvents.removeEventListener("expired", this.expired);
    clearTimeout(this.retry);
    this.retry = undefined;
    clearTimeout(this.heartbeat);
    this.heartbeat = undefined;
    if (this.socket) {
      this.detachSocket(this.socket);
      this.socket = undefined;
    }
  }
}
