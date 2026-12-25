// One bounded writer per socket. Only adjacent replaceable state may coalesce;
// key/button/wheel/release messages remain ordered. Only input whose binding
// has explicitly been retired by a new video configuration may be discarded.
const kInputExpirationMilliseconds = 5000;

export class DesktopOutbound<T> {
  private pending: {
    body: T;
    key: string;
    since: number;
    expires: boolean;
  }[] = [];
  private timer: ReturnType<typeof setTimeout> | undefined;
  private stopped = false;
  constructor(
    private socket: Pick<WebSocket, "readyState" | "bufferedAmount" | "send">,
    private encode: (body: T) => Uint8Array<ArrayBuffer>,
    private failed: (reason: string) => void,
  ) {}

  send(body: T, key = "", expires = true): void {
    if (this.stopped) return;
    const now = performance.now();
    if (key === "feedback") {
      const existing = this.pending.find((entry) => entry.key === "feedback");
      if (existing) {
        existing.body = body;
        existing.since = now;
        existing.expires = expires;
        this.flush();
        return;
      }
    } else if (key === "pointer") {
      for (let index = this.pending.length - 1; index >= 0; index--) {
        const entry = this.pending[index]!;
        if (entry.key === "") break;
        if (entry.key === "pointer") {
          entry.body = body;
          entry.since = now;
          entry.expires = expires;
          this.flush();
          return;
        }
      }
    } else {
      const previous = this.pending.at(-1);
      if (key && previous?.key === key) {
        previous.body = body;
        previous.since = now;
        previous.expires = expires;
        this.flush();
        return;
      }
    }
    if (this.pending.length >= 128) return this.fail("queue_full");
    this.pending.push({ body, key, since: now, expires });
    this.flush();
  }

  discardObsolete(predicate: (body: T) => boolean): void {
    this.pending = this.pending.filter((entry) => !predicate(entry.body));
    if (!this.pending.length) {
      clearTimeout(this.timer);
      this.timer = undefined;
    }
  }

  private flush(): void {
    clearTimeout(this.timer);
    this.timer = undefined;
    if (this.stopped) return;
    try {
      if (this.socket.readyState !== WebSocket.OPEN)
        return this.fail("socket_not_open");
      while (this.pending.length) {
        const next = this.pending[0];
        if (!next) break;
        // Never replay stale control input after a prolonged outage.
        if (
          next.expires &&
          performance.now() - next.since >= kInputExpirationMilliseconds
        )
          return this.fail("input_expired");
        if (this.socket.bufferedAmount > 16384) {
          this.timer = setTimeout(() => this.flush(), 25);
          return;
        }
        this.socket.send(this.encode(next.body));
        this.pending.shift();
      }
    } catch {
      this.fail("send_error");
    }
  }

  private fail(reason: string): void {
    this.stop();
    this.failed(reason);
  }

  stop(): void {
    this.stopped = true;
    clearTimeout(this.timer);
    this.timer = undefined;
    this.pending = [];
  }
}
