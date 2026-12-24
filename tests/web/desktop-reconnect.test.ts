import { expect, test } from "bun:test";
import { DesktopReconnect } from "../../web/src/modules/desktop/reconnect.service";
import { ultraterimal } from "../../web/src/generated/session";
import {
  desktopInputContract,
  type DesktopTicket,
  type TerminalTicket,
} from "../../web/src/modules/sessions/session.types";
import {
  openDesktopSession,
  openTerminalSession,
} from "../../web/src/modules/sessions/session.service";

const { ChannelPurpose } = ultraterimal.wire;

function reconnectHarness() {
  const globals = new Map<string, PropertyDescriptor | undefined>();
  const replace = (name: string, value: unknown) => {
    globals.set(name, Object.getOwnPropertyDescriptor(globalThis, name));
    Object.defineProperty(globalThis, name, {
      value,
      configurable: true,
      writable: true,
    });
  };

  const realSetTimeout = globalThis.setTimeout;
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

  const visibilityListeners = new Set<() => void>();
  const documentMock = {
    hidden: false,
    cookie: "",
    addEventListener(
      type: string,
      fn: () => void,
      options?: { signal?: AbortSignal },
    ) {
      if (type !== "visibilitychange") return;
      visibilityListeners.add(fn);
      options?.signal?.addEventListener("abort", () =>
        visibilityListeners.delete(fn),
      );
    },
  };
  replace("document", documentMock);

  const requests: { url: string; body: unknown }[] = [];
  const responses: (() => Promise<Response>)[] = [];
  replace("fetch", (url: string, init: RequestInit) => {
    requests.push({
      url,
      body: typeof init.body === "string" ? JSON.parse(init.body) : undefined,
    });
    const next = responses.shift();
    if (!next) throw new Error("Unexpected fetch call");
    return next();
  });

  return {
    requests,
    timers,
    documentMock,
    visibilityListeners,
    pushJson(status: number, body: unknown) {
      responses.push(
        async () =>
          ({
            ok: status >= 200 && status < 300,
            status,
            json: async () => body,
          }) as Response,
      );
    },
    fireNextTimer() {
      const first = timers.values().next().value;
      if (!first) throw new Error("No pending timer");
      timers.delete(first.id);
      first.fn();
    },
    flushMicrotasks() {
      return new Promise<void>((resolve) => {
        realSetTimeout(resolve, 0);
      });
    },
    emitVisibility(hidden: boolean) {
      documentMock.hidden = hidden;
      for (const fn of visibilityListeners) fn();
    },
    restore() {
      for (const [name, descriptor] of globals) {
        if (descriptor) Object.defineProperty(globalThis, name, descriptor);
        else Reflect.deleteProperty(globalThis, name);
      }
    },
  };
}

test("DesktopReconnect pauses while hidden, resumes on visibility, and connects on closed session", async () => {
  const h = reconnectHarness();
  try {
    const statuses: string[] = [];
    const connected: DesktopTicket[] = [];
    h.documentMock.hidden = true;
    const reconnect = new DesktopReconnect(
      "old-session",
      "dev-1",
      true,
      0,
      (ticket) => connected.push(ticket),
      (msg) => statuses.push(msg),
      () => {},
    );

    reconnect.start();
    expect(h.timers.size).toBe(0);
    expect(statuses.at(-1)).toContain("返回页面后自动重连");

    h.emitVisibility(false);
    expect(h.timers.size).toBe(1);

    h.pushJson(200, { state: "closed", end_reason: "network_error" });
    h.pushJson(200, {
      id: "new-session",
      channels: [
        { id: "c1", purpose: ChannelPurpose.DESKTOP_INPUT, ticket: "t1" },
        { id: "c2", purpose: ChannelPurpose.DESKTOP_VIDEO, ticket: "t2" },
      ],
    });
    h.fireNextTimer();
    await h.flushMicrotasks();
    await h.flushMicrotasks();

    expect(connected).toHaveLength(1);
    expect(connected[0]!.id).toBe("new-session");
    expect(h.requests[1]).toEqual({
      url: "/api/sessions",
      body: {
        device_id: "dev-1",
        kind: "desktop",
        write_control: true,
        desktop_input_contract: desktopInputContract,
        preempt: false,
        reconnect_session_id: "old-session",
      },
    });
    expect(h.visibilityListeners.size).toBe(0);
  } finally {
    h.restore();
  }
});

test("opening a session rejects duplicate or cross-purpose grants", async () => {
  const h = reconnectHarness();
  const input = {
    id: "input",
    purpose: ChannelPurpose.DESKTOP_INPUT,
    ticket: "t1",
  };
  const video = {
    id: "video",
    purpose: ChannelPurpose.DESKTOP_VIDEO,
    ticket: "t2",
  };
  const terminal: TerminalTicket["channel"] = {
    id: "ssh",
    purpose: ChannelPurpose.SSH_STREAM,
    ticket: "t3",
  };
  try {
    for (const channels of [
      [input, { ...input, id: "other" }],
      [input, { ...video, id: input.id }],
      [input, terminal],
      [input, { ...video, ticket: "" }],
    ]) {
      h.pushJson(200, { id: "session", channels });
      await expect(
        openDesktopSession("dev", { writeControl: true, preempt: false }),
      ).rejects.toThrow();
    }
    h.pushJson(200, { id: "session", channels: [input] });
    await expect(openTerminalSession("dev", {})).rejects.toThrow();
    h.pushJson(200, { id: "session", channels: [terminal] });
    const ticket = await openTerminalSession("dev", { approvalId: "approved" });
    expect(ticket).toEqual({ id: "session", channel: terminal });
    expect(h.requests.at(-1)?.body).toEqual({
      device_id: "dev",
      kind: "ssh",
      write_control: true,
      preempt: false,
      approval_id: "approved",
    });
  } finally {
    h.restore();
  }
});

test("DesktopReconnect stops on preemption and enforces bounded maxAttempts", async () => {
  const h = reconnectHarness();
  try {
    const statuses: string[] = [];
    const preempted = new DesktopReconnect(
      "old-session",
      "dev-1",
      true,
      0,
      () => {},
      (msg) => statuses.push(msg),
      () => {},
    );
    h.pushJson(200, { state: "closed", end_reason: "preempted" });
    await preempted.resume();
    expect(statuses.at(-1)).toContain("已被接管");
    expect(h.timers.size).toBe(0);

    const boundedStatuses: string[] = [];
    const bounded = new DesktopReconnect(
      "old-session",
      "dev-1",
      true,
      0,
      () => {},
      (msg) => boundedStatuses.push(msg),
      () => {},
      2,
    );
    bounded.start();
    expect(h.timers.size).toBe(1);
    bounded.start();
    expect(h.timers.size).toBe(1);
    bounded.start();
    expect(h.timers.size).toBe(0);
    expect(boundedStatuses.at(-1)).toContain("请手动重新连接");
  } finally {
    h.restore();
  }
});
