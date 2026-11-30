import { expect, test } from "bun:test";
import { ultraterimal } from "../../web/src/generated/session";
import { DesktopInput } from "../../web/src/sessions/desktop/input.session";

const Kind = ultraterimal.wire.InputEvent.Kind;

function inputHarness() {
  const globals = new Map<string, PropertyDescriptor | undefined>();
  const replace = (name: string, value: unknown) => {
    globals.set(name, Object.getOwnPropertyDescriptor(globalThis, name));
    Object.defineProperty(globalThis, name, {
      value,
      configurable: true,
      writable: true,
    });
  };

  const canvasListeners = new Map<string, Set<(event: unknown) => void>>();
  const addListener =
    (map: Map<string, Set<(event: unknown) => void>>) =>
    (
      type: string,
      fn: (event: unknown) => void,
      options?: { signal?: AbortSignal },
    ) => {
      let set = map.get(type);
      if (!set) {
        set = new Set();
        map.set(type, set);
      }
      set.add(fn);
      options?.signal?.addEventListener("abort", () => set.delete(fn));
    };

  const capturedPointers = new Set<number>();
  const canvas = {
    width: 1000,
    height: 500,
    tabIndex: -1,
    dataset: {} as Record<string, string>,
    addEventListener: addListener(canvasListeners),
    focus() {
      documentMock.activeElement = canvas;
    },
    getBoundingClientRect() {
      return { left: 10, top: 20, width: 500, height: 250 };
    },
    setPointerCapture(id: number) {
      capturedPointers.add(id);
    },
    hasPointerCapture(id: number) {
      return capturedPointers.has(id);
    },
    releasePointerCapture(id: number) {
      capturedPointers.delete(id);
    },
  };

  const documentListeners = new Map<string, Set<(event: unknown) => void>>();
  const documentMock = {
    hidden: false,
    activeElement: canvas as unknown,
    addEventListener: addListener(documentListeners),
  };

  const windowListeners = new Map<string, Set<(event: unknown) => void>>();
  replace("navigator", { platform: "Win32" });
  replace("document", documentMock);
  replace("window", {
    addEventListener: addListener(windowListeners),
    setTimeout,
  });
  replace("WheelEvent", { DOM_DELTA_LINE: 1, DOM_DELTA_PAGE: 2 });
  replace("requestAnimationFrame", (cb: FrameRequestCallback) => {
    cb(performance.now());
    return 1;
  });
  replace("cancelAnimationFrame", () => {});

  return {
    canvas: canvas as unknown as HTMLCanvasElement,
    emitCanvas(type: string, event: Record<string, unknown>) {
      for (const fn of canvasListeners.get(type) ?? []) fn(event);
    },
    restore() {
      for (const [name, descriptor] of globals) {
        if (descriptor) Object.defineProperty(globalThis, name, descriptor);
        else Reflect.deleteProperty(globalThis, name);
      }
    },
  };
}

test("DesktopInput handles keys, inferred shift, pointer clicks, wheel, shortcuts, and release", () => {
  const h = inputHarness();
  try {
    const sent: ultraterimal.wire.IInputEvent[] = [];
    const input = new DesktopInput(
      h.canvas,
      (event) => sent.push(event),
      { width: 1000, height: 500 },
      () => false,
    );

    // Key with shiftKey held infers Left Shift (0xa0) before the key press.
    h.emitCanvas("keydown", {
      code: "KeyA",
      key: "A",
      location: 0,
      shiftKey: true,
      ctrlKey: false,
      metaKey: false,
      repeat: false,
      isComposing: false,
      preventDefault() {},
    });
    expect(sent).toEqual([
      { kind: Kind.KEY, code: 0xa0, pressed: true },
      { kind: Kind.KEY, code: 0x41, pressed: true },
    ]);

    // Mouse pointerdown maps client coordinates into remote source dimensions.
    sent.length = 0;
    h.emitCanvas("pointerdown", {
      pointerType: "mouse",
      pointerId: 1,
      clientX: 260,
      clientY: 145,
      buttons: 1,
      preventDefault() {},
    });
    expect(sent).toEqual([
      { kind: Kind.POINTER_MOVE, x: 500, y: 250 },
      { kind: Kind.BUTTON, code: 0, pressed: true },
    ]);

    // Wheel scales DOM_DELTA_LINE and accumulates cleanly.
    sent.length = 0;
    h.emitCanvas("wheel", {
      deltaMode: 1,
      deltaX: 0,
      deltaY: -3,
      preventDefault() {},
    });
    expect(sent).toEqual([{ kind: Kind.WHEEL, code: 0, wheelDelta: 120 }]);

    // shortcut() releases held inputs first, then presses and releases chord in reverse.
    sent.length = 0;
    expect(input.shortcut(["ControlLeft", "KeyC"])).toBe(true);
    expect(sent).toEqual([
      { kind: Kind.RELEASE_ALL },
      { kind: Kind.KEY, code: 0xa2, pressed: true },
      { kind: Kind.KEY, code: 0x43, pressed: true },
      { kind: Kind.KEY, code: 0x43, pressed: false },
      { kind: Kind.KEY, code: 0xa2, pressed: false },
    ]);

    sent.length = 0;
    expect(input.secureAttention()).toBe(true);
    expect(sent).toEqual([{ kind: Kind.SECURE_ATTENTION }]);

    input.dispose();
    expect(input.secureAttention()).toBe(false);
  } finally {
    h.restore();
  }
});
