import { authEvents, record, text } from "../../lib/http";
import { parseDevice } from "../../modules/devices/device.schema";
import type { Device } from "../../modules/devices/device.types";
import {
  parseApproval,
  telegramInfo,
} from "../../modules/identity/identity.schema";
import type {
  Approval,
  TelegramInfo,
} from "../../modules/identity/identity.types";

type StatusUpdate =
  | { type: "snapshot"; devices: Device[] }
  | { type: "upsert"; device: Device }
  | { type: "remove"; id: string }
  | { type: "account"; approvals: Approval[]; telegram: TelegramInfo };

class Snapshot<T extends { id: string }> {
  private readonly items = new Map<string, T>();
  private nextPage = 0;

  append(
    event: Record<string, unknown>,
    rows: unknown,
    parse: (row: unknown) => T,
  ): T[] | undefined {
    if (
      event.page !== this.nextPage ||
      typeof event.last !== "boolean" ||
      !Array.isArray(rows) ||
      (!event.last && !rows.length)
    )
      throw new Error("快照分页错误");
    for (const row of rows) {
      const item = parse(row);
      if (!item.id || this.items.has(item.id)) throw new Error("快照标识错误");
      this.items.set(item.id, item);
    }
    this.nextPage++;
    if (event.last) return Array.from(this.items.values());
  }
}

class StatusFeed {
  private devices: Snapshot<Device> | undefined = new Snapshot();
  private approvals: Snapshot<Approval> | undefined;

  accept(event: Record<string, unknown>): StatusUpdate | undefined {
    if (this.devices) {
      if (event.type !== "snapshot") throw new Error("尚未收到完整设备快照");
      const devices = this.devices.append(event, event.devices, parseDevice);
      if (!devices) return;
      this.devices = undefined;
      return { type: "snapshot", devices };
    }
    if (event.type === "account") {
      this.approvals ??= new Snapshot();
      const approvals = this.approvals.append(
        event,
        event.approvals,
        parseApproval,
      );
      if (!approvals) return;
      this.approvals = undefined;
      approvals.sort((a, b) => b.expiresAt - a.expiresAt);
      return {
        type: "account",
        approvals,
        telegram: telegramInfo(event.telegram),
      };
    }
    if (this.approvals) throw new Error("尚未收到完整申请快照");
    switch (event.type) {
      case "upsert":
        return { type: "upsert", device: parseDevice(event.device) };
      case "remove":
        return { type: "remove", id: text(event.id) };
      default:
        throw new Error("状态消息类型错误");
    }
  }
}

export class StatusSession {
  private socket: WebSocket | undefined;
  private retry: ReturnType<typeof setTimeout> | undefined;
  private heartbeat: ReturnType<typeof setTimeout> | undefined;
  private stopped = false;
  private failures = 0;
  private readonly expired = () => this.close();
  constructor(
    private readonly update: (event: StatusUpdate) => void,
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
    const feed = new StatusFeed();
    const heartbeat = () => {
      clearTimeout(this.heartbeat);
      this.heartbeat = setTimeout(() => this.reconnectSocket(socket), 45000);
    };
    heartbeat();
    socket.onopen = heartbeat;
    socket.onmessage = (message: MessageEvent<unknown>) => {
      if (this.stopped || this.socket !== socket) return;
      try {
        if (typeof message.data !== "string" || message.data.length > 1048576)
          throw new Error("状态消息格式错误");
        const event = record(JSON.parse(message.data));
        heartbeat();
        if (event.type === "ping") {
          this.failures = 0;
          socket.send('{"type":"pong"}');
          return;
        }
        const update = feed.accept(event);
        if (!update) return;
        this.update(update);
        this.failures = 0;
      } catch {
        this.reconnectSocket(socket);
      }
    };
    socket.onclose = () => this.reconnectSocket(socket);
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
