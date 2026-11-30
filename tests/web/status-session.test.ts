import { expect, test } from "bun:test";
import { authEvents } from "../../web/src/lib/http";
import { StatusSession } from "../../web/src/sessions/status/status.session";

function statusHarness() {
  const globals = new Map<string, PropertyDescriptor | undefined>();
  const replace = (name: string, value: unknown) => {
    globals.set(name, Object.getOwnPropertyDescriptor(globalThis, name));
    Object.defineProperty(globalThis, name, {
      value,
      configurable: true,
      writable: true,
    });
  };

  type TimerEntry = { id: number; fn: () => void; delay: number };
  let nextTimer = 1;
  const timers = new Map<number, TimerEntry>();
  replace("setTimeout", (fn: () => void, delay = 0) => {
    const id = nextTimer++;
    timers.set(id, { id, fn, delay });
    return id;
  });
  replace("clearTimeout", (id: number | undefined) => {
    if (id !== undefined) timers.delete(id);
  });

  const sockets: MockStatusSocket[] = [];
  class MockStatusSocket {
    onopen: (() => void) | null = null;
    onmessage: ((event: { data: unknown }) => void) | null = null;
    onclose: (() => void) | null = null;
    sent: string[] = [];
    closed = false;
    throwOnSend = false;

    constructor(readonly url: string) {
      sockets.push(this);
    }

    send(data: string) {
      if (this.throwOnSend) throw new Error("socket send failed");
      this.sent.push(data);
    }

    close() {
      this.closed = true;
    }
  }

  replace("WebSocket", MockStatusSocket);
  replace("location", { protocol: "https:", host: "panel.example.test" });

  return {
    sockets,
    timers,
    fireTimerWithDelay(delay: number) {
      const entry = [...timers.values()].find((item) => item.delay === delay);
      if (!entry) throw new Error(`Missing timer with delay ${delay}`);
      timers.delete(entry.id);
      entry.fn();
    },
    restore() {
      for (const [name, descriptor] of globals) {
        if (descriptor) Object.defineProperty(globalThis, name, descriptor);
        else Reflect.deleteProperty(globalThis, name);
      }
    },
  };
}

test("StatusSession reconnects on transient pong send failure and heartbeat timeout", () => {
  const h = statusHarness();
  try {
    const events: Record<string, unknown>[] = [];
    const failures: string[] = [];
    const session = new StatusSession(
      (event) => events.push(event),
      (message) => failures.push(message),
      "administration",
    );

    expect(h.sockets).toHaveLength(1);
    const first = h.sockets[0]!;
    expect(first.url).toBe(
      "wss://panel.example.test/api/events?scope=administration",
    );

    first.onmessage?.({ data: '{"type":"ping"}' });
    expect(first.sent).toEqual(['{"type":"pong"}']);
    expect(failures).toEqual([]);

    // Transient pong send error must trigger reconnect, not permanent close.
    first.throwOnSend = true;
    first.onmessage?.({ data: '{"type":"ping"}' });
    expect(first.closed).toBe(true);
    expect(failures.at(-1)).toContain("自动重连");

    // Fire 1s backoff timer to create the second socket.
    h.fireTimerWithDelay(1000);
    expect(h.sockets).toHaveLength(2);
    const second = h.sockets[1]!;

    // Receiving a valid ping resets failure backoff back to 1s.
    second.onmessage?.({ data: '{"type":"ping"}' });
    expect(second.sent).toEqual(['{"type":"pong"}']);

    // Heartbeat timeout immediately detaches and schedules reconnect (1s again).
    h.fireTimerWithDelay(45000);
    expect(second.closed).toBe(true);
    h.fireTimerWithDelay(1000);
    expect(h.sockets).toHaveLength(3);

    const third = h.sockets[2]!;
    third.onmessage?.({ data: '{"type":"snapshot","devices":[]}' });
    expect(events).toEqual([{ type: "snapshot", devices: [] }]);

    // authEvents("expired") stops session permanently.
    authEvents.dispatchEvent(new Event("expired"));
    expect(third.closed).toBe(true);
    expect(h.timers.size).toBe(0);
    session.close();
  } finally {
    h.restore();
  }
});

test("StatusSession closes permanently on malformed JSON payload", () => {
  const h = statusHarness();
  try {
    const failures: string[] = [];
    const session = new StatusSession(
      () => {},
      (message) => failures.push(message),
    );
    const first = h.sockets[0]!;
    first.onmessage?.({ data: "not-json" });
    expect(first.closed).toBe(true);
    expect(failures).toEqual(["状态消息格式错误，请重新加载页面"]);
    expect(h.timers.size).toBe(0);
    session.close();
  } finally {
    h.restore();
  }
});
