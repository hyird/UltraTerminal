import { expect, test } from "bun:test";
import { authEvents } from "../../web/src/lib/http";
import { observeDevices } from "../../web/src/modules/devices/device.service";
import type { Device } from "../../web/src/modules/devices/device.types";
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

    emit(event: unknown) {
      this.onmessage?.({ data: JSON.stringify(event) });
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
    third.emit({ type: "snapshot", page: 0, last: true, devices: [] });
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

function device(id: string) {
  return {
    id,
    name: `Device ${id}`,
    platform: "windows-x64",
    online: true,
    can_manage: false,
    enrolled: true,
    desktop: true,
    write_control: true,
    manage_credentials: false,
    capture_available: false,
    terminal_available: false,
    windows_login_available: false,
    verification_method: "direct",
  };
}

function page(page: number, last: boolean, ...devices: unknown[]) {
  return { type: "snapshot", page, last, devices };
}

test("device feed publishes complete pages atomically before deltas and account updates", () => {
  const h = statusHarness();
  const snapshots: Device[][] = [];
  const upserts: Device[] = [];
  const removals: string[] = [];
  const approvals: string[][] = [];
  const telegram: string[] = [];
  const failures: string[] = [];
  const close = observeDevices(
    (items) => snapshots.push(items),
    (item) => upserts.push(item),
    (id) => removals.push(id),
    (items) => approvals.push(items.map((item) => item.id)),
    (message) => failures.push(message),
    "personal",
    (item) => telegram.push(item.telegramId),
  );
  try {
    const socket = h.sockets[0]!;
    socket.emit(page(0, false, device("first")));
    socket.emit({ type: "ping" });
    expect(socket.sent).toEqual(['{"type":"pong"}']);
    expect(snapshots).toEqual([]);
    socket.emit(
      page(1, true, { ...device("second"), terminal_available: true }),
    );
    expect(snapshots.map((items) => items.map((item) => item.id))).toEqual([
      ["first", "second"],
    ]);
    expect(snapshots[0]?.[0]).toMatchObject({
      captureAvailable: false,
      terminalAvailable: false,
      windowsLoginAvailable: false,
    });
    expect(snapshots[0]?.[1]?.terminalAvailable).toBe(true);
    socket.emit({
      type: "upsert",
      device: { ...device("first"), online: false },
    });
    socket.emit({ type: "remove", id: "second" });
    const account = {
      type: "account",
      telegram: { bot_username: "bot", telegram_id: "account" },
    };
    const entry = { device_id: "first", state: "pending", write_control: true };
    socket.emit({
      ...account,
      page: 0,
      last: false,
      approvals: [{ ...entry, id: "a", expires_at: 1 }],
    });
    expect(approvals).toEqual([]);
    expect(telegram).toEqual([]);
    socket.emit({
      ...account,
      page: 1,
      last: true,
      approvals: [{ ...entry, id: "b", expires_at: 2 }],
    });
    socket.emit({ ...account, page: 0, last: true, approvals: [] });
    expect(upserts.map((item) => [item.id, item.online])).toEqual([
      ["first", false],
    ]);
    expect(removals).toEqual(["second"]);
    expect(approvals).toEqual([["b", "a"], []]);
    expect(telegram).toEqual(["account", "account"]);
    expect(failures).toEqual([]);
    socket.emit({
      ...account,
      page: 0,
      last: false,
      approvals: [{ ...entry, id: "c", expires_at: 3 }],
    });
    socket.emit({
      ...account,
      page: 1,
      last: true,
      approvals: [{ ...entry, id: "c", expires_at: 4 }],
    });
    expect(socket.closed).toBe(true);
    expect(approvals).toEqual([["b", "a"], []]);
  } finally {
    close();
    h.restore();
  }
});

test("a new status socket discards partial pages and ignores delayed old messages", () => {
  const h = statusHarness();
  const snapshots: string[][] = [];
  const session = new StatusSession(
    (event) => {
      if (event.type === "snapshot")
        snapshots.push(event.devices.map((item) => item.id));
    },
    () => {},
  );
  try {
    const first = h.sockets[0]!;
    first.emit(page(0, true, device("old")));
    first.onclose?.();
    h.fireTimerWithDelay(1000);
    const second = h.sockets[1]!;
    const stale = second.onmessage;
    second.emit(page(0, false, device("discard")));
    second.onclose?.();
    h.fireTimerWithDelay(2000);
    const third = h.sockets[2]!;
    third.emit(page(0, false, device("new")));
    stale?.({ data: JSON.stringify(page(1, true, device("late"))) });
    expect(snapshots).toEqual([["old"]]);
    third.emit(page(1, true, device("discard")));
    expect(snapshots).toEqual([["old"], ["new", "discard"]]);
  } finally {
    session.close();
    h.restore();
  }
});

const invalidFeeds = [
  { name: "missing first page", events: [page(1, true)] },
  {
    name: "missing page index",
    events: [{ type: "snapshot", devices: [], last: true }],
  },
  {
    name: "missing last flag",
    events: [{ type: "snapshot", devices: [], page: 0 }],
  },
  { name: "non-boolean last", events: [{ ...page(0, true), last: 1 }] },
  { name: "non-array devices", events: [{ ...page(0, true), devices: {} }] },
  { name: "gap", events: [page(0, false, device("a")), page(2, true)] },
  {
    name: "repeated page",
    events: [page(0, false, device("a")), page(0, true)],
  },
  { name: "duplicate id", events: [page(0, true, device("a"), device("a"))] },
  {
    name: "duplicate id across pages",
    events: [page(0, false, device("a")), page(1, true, device("a"))],
  },
  { name: "empty id", events: [page(0, true, device(""))] },
  {
    name: "invalid final entry",
    events: [page(0, false, device("a")), page(1, true, null)],
  },
  { name: "early upsert", events: [{ type: "upsert", device: device("a") }] },
  {
    name: "early removal",
    events: [page(0, false, device("a")), { type: "remove", id: "a" }],
  },
  ...[
    "capture_available",
    "terminal_available",
    "windows_login_available",
  ].flatMap((field) =>
    [undefined, "false"].map((value) => ({
      name: `${field} ${value === undefined ? "missing" : "not a boolean"}`,
      events: [page(0, false, { ...device("a"), [field]: value })],
    })),
  ),
];

for (const { name, events } of invalidFeeds) {
  test(`status feed reconnects without publishing invalid data: ${name}`, () => {
    const h = statusHarness();
    const updates: unknown[] = [];
    const session = new StatusSession(
      (event) => updates.push(event),
      () => {},
    );
    try {
      const first = h.sockets[0]!;
      for (const event of events) first.emit(event);
      expect(first.closed).toBe(true);
      expect(updates).toEqual([]);
      h.fireTimerWithDelay(1000);
      h.sockets[1]!.emit(page(0, true));
      expect(updates).toEqual([{ type: "snapshot", devices: [] }]);
    } finally {
      session.close();
      h.restore();
    }
  });
}

test("StatusSession resynchronizes after malformed JSON", () => {
  const h = statusHarness();
  const updates: unknown[] = [];
  const session = new StatusSession(
    (event) => updates.push(event),
    () => {},
  );
  try {
    const first = h.sockets[0]!;
    first.emit(page(0, false, device("a")));
    first.onmessage?.({ data: "not-json" });
    expect(first.closed).toBe(true);
    h.fireTimerWithDelay(1000);
    h.sockets[1]!.emit(page(0, true));
    expect(updates).toEqual([{ type: "snapshot", devices: [] }]);
  } finally {
    session.close();
    h.restore();
  }
});
