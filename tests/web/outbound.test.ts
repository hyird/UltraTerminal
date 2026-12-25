import { expect, test } from "bun:test";
import { DesktopOutbound } from "../../web/src/sessions/desktop/outbound.session";

class Socket {
  readyState: WebSocket["readyState"] = WebSocket.OPEN;
  bufferedAmount = 32768;
  sent: number[] = [];
  send(data: Parameters<WebSocket["send"]>[0]) {
    if (!(data instanceof Uint8Array)) throw new Error("Unexpected encoding");
    this.sent.push(data[0]!);
  }
}

type Command = { id: number; generation: number; input: boolean };
function fixture() {
  const socket = new Socket();
  const failures: string[] = [];
  const writer = new DesktopOutbound<Command>(
    socket,
    (body) => new Uint8Array([body.id]),
    (reason) => failures.push(reason),
  );
  return { socket, failures, writer };
}

test("retire only unsent input from the confirmed obsolete generation", () => {
  const { socket, failures, writer } = fixture();
  try {
    writer.send({ id: 1, generation: 1, input: true });
    writer.send({ id: 2, generation: 0, input: false });
    writer.send({ id: 3, generation: 2, input: true });
    const retired = (body: Command) => body.input && body.generation < 2;
    writer.discardObsolete(retired);
    // Disposing the old adapter can append another old RELEASE_ALL.
    writer.send({ id: 4, generation: 1, input: true });
    writer.discardObsolete(retired);
    socket.bufferedAmount = 0;
    writer.send({ id: 5, generation: 2, input: false });
    expect(socket.sent).toEqual([2, 3, 5]);
    expect(failures).toEqual([]);
  } finally {
    writer.stop();
  }
});

test("current-generation presses and releases remain ordered", () => {
  const { socket, failures, writer } = fixture();
  try {
    writer.send({ id: 1, generation: 2, input: true });
    writer.send({ id: 2, generation: 2, input: true });
    writer.discardObsolete((body) => body.input && body.generation < 2);
    socket.bufferedAmount = 0;
    writer.send({ id: 3, generation: 2, input: false });
    expect(socket.sent).toEqual([1, 2, 3]);
    expect(failures).toEqual([]);
  } finally {
    writer.stop();
  }
});

test("retiring a full obsolete queue frees its bounded capacity", () => {
  const { socket, failures, writer } = fixture();
  try {
    for (let id = 0; id < 128; id++) {
      writer.send({ id, generation: 1, input: true });
    }
    writer.discardObsolete((body) => body.input && body.generation < 2);
    socket.bufferedAmount = 0;
    writer.send({ id: 200, generation: 2, input: true });
    expect(socket.sent).toEqual([200]);
    expect(failures).toEqual([]);
  } finally {
    writer.stop();
  }
});

test("coalescing replaceable messages refreshes age and non-expiring control messages survive congestion", () => {
  const originalPerformance = globalThis.performance;
  let now = 100;
  Object.defineProperty(globalThis, "performance", {
    value: { now: () => now },
    configurable: true,
  });
  const { writer } = fixture();
  try {
    writer.send({ id: 10, generation: 2, input: true }, "pointer", true);
    writer.send({ id: 99, generation: 0, input: false }, "feedback", false);
    now = 900;
    writer.send({ id: 11, generation: 2, input: true }, "pointer", true);
    // Reorder test: when pointer stays at front, refreshing its coalesced age keeps it fresh at t=1500.
    writer.stop();

    const second = fixture();
    try {
      now = 100;
      second.writer.send(
        { id: 21, generation: 2, input: true },
        "pointer",
        true,
      );
      now = 900;
      second.writer.send(
        { id: 22, generation: 2, input: true },
        "pointer",
        true,
      );
      now = 1500;
      second.socket.bufferedAmount = 0;
      second.writer.send(
        { id: 23, generation: 0, input: false },
        "feedback",
        false,
      );
      expect(second.socket.sent).toEqual([22, 23]);
      expect(second.failures).toEqual([]);

      second.socket.bufferedAmount = 32768;
      now = 2000;
      second.writer.send(
        { id: 30, generation: 0, input: false },
        "feedback",
        false,
      );
      now = 3500;
      second.socket.bufferedAmount = 0;
      second.writer.send({ id: 31, generation: 2, input: true });
      expect(second.socket.sent).toEqual([22, 23, 30, 31]);
      expect(second.failures).toEqual([]);
    } finally {
      second.writer.stop();
    }
  } finally {
    writer.stop();
    Object.defineProperty(globalThis, "performance", {
      value: originalPerformance,
      configurable: true,
    });
  }
});

test("alternating pointer and feedback coalesce without filling queue or expiring during 2.5s stall", () => {
  const originalPerformance = globalThis.performance;
  let now = 1000;
  Object.defineProperty(globalThis, "performance", {
    value: { now: () => now },
    configurable: true,
  });
  const { socket, failures, writer } = fixture();
  try {
    for (let i = 0; i < 100; i++) {
      now = 1000 + i * 25;
      writer.send({ id: i * 2, generation: 2, input: true }, "pointer", true);
      writer.send(
        { id: i * 2 + 1, generation: 0, input: false },
        "feedback",
        false,
      );
    }
    socket.bufferedAmount = 0;
    writer.send({ id: 250, generation: 2, input: true }, "pointer", true);
    expect(socket.sent).toEqual([250, 199]);
    expect(failures).toEqual([]);
  } finally {
    writer.stop();
    Object.defineProperty(globalThis, "performance", {
      value: originalPerformance,
      configurable: true,
    });
  }
});

test("pointer coalescing never crosses discrete input and expires after 5s stall", () => {
  const originalPerformance = globalThis.performance;
  let now = 100;
  Object.defineProperty(globalThis, "performance", {
    value: { now: () => now },
    configurable: true,
  });
  const { socket, failures, writer } = fixture();
  try {
    writer.send({ id: 1, generation: 2, input: true }, "pointer", true);
    writer.send({ id: 2, generation: 2, input: true }, "", true);
    writer.send({ id: 3, generation: 2, input: true }, "pointer", true);
    writer.send({ id: 4, generation: 0, input: false }, "feedback", false);
    writer.send({ id: 5, generation: 2, input: true }, "pointer", true);
    now = 3000;
    socket.bufferedAmount = 0;
    writer.send({ id: 6, generation: 0, input: false }, "feedback", false);
    expect(socket.sent).toEqual([1, 2, 5, 6]);
    expect(failures).toEqual([]);

    socket.bufferedAmount = 32768;
    now = 4000;
    writer.send({ id: 10, generation: 2, input: true }, "", true);
    now = 8999;
    writer.send({ id: 11, generation: 0, input: false }, "feedback", false);
    expect(failures).toEqual([]);
    now = 9000;
    writer.send({ id: 12, generation: 0, input: false }, "feedback", false);
    expect(failures).toEqual(["input_expired"]);
  } finally {
    writer.stop();
    Object.defineProperty(globalThis, "performance", {
      value: originalPerformance,
      configurable: true,
    });
  }
});
