import { expect, test } from "bun:test";
import { ultraterimal } from "../../web/src/generated/session";
import {
  DesktopImeProxy,
  asciiKeyStroke,
  chunkUtf8Text,
} from "../../web/src/sessions/desktop/input.protocol";
import {
  DesktopInput,
  type VirtualModifierSnapshot,
} from "../../web/src/sessions/desktop/input.session";
import {
  applyTrackpadAcceleration,
  clampViewportTransform,
  classifyTwoFingerMotion,
  clientToRemotePoint,
  computePinchTransform,
  type DesktopViewportTransform,
} from "../../web/src/sessions/desktop/touch_gesture.protocol";

const Kind = ultraterimal.wire.InputEvent.Kind;

function desktopInputHarness() {
  const saved = new Map<string, PropertyDescriptor | undefined>();
  const replace = (target: object, name: string, value: unknown) => {
    saved.set(name, Object.getOwnPropertyDescriptor(target, name));
    Object.defineProperty(target, name, {
      value,
      configurable: true,
      writable: true,
    });
  };

  const canvasListeners = new Map<string, Array<(event: unknown) => void>>();
  const windowListeners = new Map<string, Array<(event: unknown) => void>>();
  const docListeners = new Map<string, Array<(event: unknown) => void>>();
  const captures = new Set<number>();

  const mockCanvas = {
    tabIndex: -1,
    dataset: {} as Record<string, string>,
    width: 1920,
    height: 1080,
    addEventListener(type: string, listener: (event: unknown) => void) {
      const list = canvasListeners.get(type) ?? [];
      list.push(listener);
      canvasListeners.set(type, list);
    },
    focus() {
      mockDocument.activeElement = mockCanvas;
    },
    getBoundingClientRect() {
      return {
        left: 0,
        top: 0,
        width: 400,
        height: 225,
        right: 400,
        bottom: 225,
      };
    },
    setPointerCapture(id: number) {
      captures.add(id);
    },
    hasPointerCapture(id: number) {
      return captures.has(id);
    },
    releasePointerCapture(id: number) {
      captures.delete(id);
    },
  };

  const mockDocument = {
    hidden: false,
    activeElement: null as unknown,
    addEventListener(type: string, listener: (event: unknown) => void) {
      const list = docListeners.get(type) ?? [];
      list.push(listener);
      docListeners.set(type, list);
    },
  };

  const mockWindow = {
    setTimeout: globalThis.setTimeout.bind(globalThis),
    addEventListener(type: string, listener: (event: unknown) => void) {
      const list = windowListeners.get(type) ?? [];
      list.push(listener);
      windowListeners.set(type, list);
    },
  };

  replace(globalThis, "document", mockDocument);
  replace(globalThis, "window", mockWindow);
  replace(globalThis, "navigator", { platform: "Linux armv8l" });
  replace(globalThis, "requestAnimationFrame", (cb: () => void) => {
    cb();
    return 1;
  });
  replace(globalThis, "cancelAnimationFrame", () => {});

  const emitCanvas = (type: string, event: Record<string, unknown>) => {
    const full = {
      preventDefault() {},
      ...event,
    };
    for (const listener of canvasListeners.get(type) ?? []) {
      listener(full);
    }
  };

  return {
    canvas: mockCanvas as unknown as HTMLCanvasElement,
    emitCanvas,
    restore() {
      for (const [name, desc] of saved) {
        if (desc) Object.defineProperty(globalThis, name, desc);
        else Reflect.deleteProperty(globalThis, name);
      }
    },
  };
}

test("touch gesture helpers clamp transforms, compute pinch anchor, and classify motions", () => {
  const slow = applyTrackpadAcceleration(4, 0, 32);
  const fast = applyTrackpadAcceleration(40, 0, 16);
  expect(slow.x).toBeLessThan(4);
  expect(fast.x).toBeGreaterThan(60);

  const remote = clientToRemotePoint(
    250,
    150,
    { left: 50, top: 50, width: 400, height: 200 },
    1920,
    1080,
  );
  expect(remote).toEqual({ x: 960, y: 540 });

  const clampedReset = clampViewportTransform(
    { scale: 0.5, panX: 120, panY: -80 },
    400,
    700,
    400,
    225,
  );
  expect(clampedReset).toEqual({ scale: 1, panX: 0, panY: 0 });

  const pinched = computePinchTransform(
    { scale: 1, panX: 0, panY: 0 },
    { x: 200, y: 350 },
    { x: 200, y: 350 },
    2,
    { left: 0, top: 0, width: 400, height: 700 },
    400,
    225,
  );
  expect(pinched.scale).toBe(2);
  expect(pinched.panX).toBeCloseTo(-200, 1);

  expect(
    classifyTwoFingerMotion(
      { x: 100, y: 200 },
      { x: 200, y: 200 },
      { x: 60, y: 200 },
      { x: 240, y: 200 },
      false,
      false,
    ),
  ).toBe("pinch");

  expect(
    classifyTwoFingerMotion(
      { x: 100, y: 200 },
      { x: 200, y: 200 },
      { x: 100, y: 170 },
      { x: 200, y: 170 },
      false,
      false,
    ),
  ).toBe("scroll");

  expect(
    classifyTwoFingerMotion(
      { x: 100, y: 200 },
      { x: 200, y: 200 },
      { x: 60, y: 200 },
      { x: 240, y: 200 },
      true,
      true,
    ),
  ).toBe("undecided");

  expect(
    classifyTwoFingerMotion(
      { x: 100, y: 200 },
      { x: 200, y: 200 },
      { x: 100, y: 160 },
      { x: 200, y: 160 },
      true,
      true,
    ),
  ).toBe("scroll");
});

test("asciiKeyStroke and chunkUtf8Text map ASCII and split UTF-8 cleanly on codepoint boundaries", () => {
  expect(asciiKeyStroke("a")).toEqual({ code: 0x41, shift: false });
  expect(asciiKeyStroke("A")).toEqual({ code: 0x41, shift: true });
  expect(asciiKeyStroke("!")).toEqual({ code: 0x31, shift: true });
  expect(asciiKeyStroke("\n")).toEqual({ code: 0x0d, shift: false });
  expect(asciiKeyStroke("中")).toBeNull();

  const text = "你好🚀".repeat(60);
  const chunks = chunkUtf8Text(text + "\0", 32);
  expect(chunks.length).toBeGreaterThan(1);
  for (const chunk of chunks) {
    expect(new TextEncoder().encode(chunk).length).toBeLessThanOrEqual(32);
    expect(chunk.includes("\0")).toBe(false);
  }
  expect(chunks.join("")).toBe(text);
});

test("DesktopInput handles trackpad gestures, direct touch, pinch zoom, and Unicode/fallback text", () => {
  const env = desktopInputHarness();
  try {
    const sent: ultraterimal.wire.IInputEvent[] = [];
    let cursorPos = { x: 960, y: 540 };
    let cursorVisible = false;
    let transform: DesktopViewportTransform = { scale: 1, panX: 0, panY: 0 };
    let latestSticky: VirtualModifierSnapshot = {};

    const input = new DesktopInput(
      env.canvas,
      (ev) => sent.push(ev),
      { width: 1920, height: 1080 },
      () => false,
      {
        touchMode: "trackpad",
        cursor: {
          getPosition: () => cursorPos,
          setPosition: (x, y) => {
            cursorPos = { x, y };
          },
          setVisible: (v) => {
            cursorVisible = v;
          },
        },
        getViewportTransform: () => transform,
        setViewportTransform: (next) => {
          transform = next;
        },
        getViewportMetrics: () => ({
          viewportRect: {
            left: 0,
            top: 0,
            width: 400,
            height: 225,
            right: 400,
            bottom: 225,
            x: 0,
            y: 0,
            toJSON: () => ({}),
          } as DOMRect,
          baseWidth: 400,
          baseHeight: 225,
        }),
        onStickyModifiersChange: (modifiers) => {
          latestSticky = modifiers;
        },
      },
    );

    // 1. Trackpad single-finger move + tap = relative move + left click.
    env.emitCanvas("pointerdown", {
      pointerType: "touch",
      pointerId: 1,
      clientX: 100,
      clientY: 100,
    });
    expect(cursorVisible).toBe(true);
    env.emitCanvas("pointermove", {
      pointerType: "touch",
      pointerId: 1,
      clientX: 120,
      clientY: 110,
    });
    env.emitCanvas("pointerup", {
      pointerType: "touch",
      pointerId: 1,
      clientX: 120,
      clientY: 110,
    });
    expect(sent.some((e) => e.kind === Kind.POINTER_MOVE)).toBe(true);
    expect(cursorPos.x).toBeGreaterThan(960);

    sent.length = 0;
    env.emitCanvas("pointerdown", {
      pointerType: "touch",
      pointerId: 2,
      clientX: 100,
      clientY: 100,
    });
    env.emitCanvas("pointerup", {
      pointerType: "touch",
      pointerId: 2,
      clientX: 100,
      clientY: 100,
    });
    expect(sent.map((e) => [e.kind, e.code, e.pressed])).toEqual([
      [Kind.BUTTON, 0, true],
      [Kind.BUTTON, 0, false],
    ]);

    // 2. Two-finger tap = right click.
    sent.length = 0;
    env.emitCanvas("pointerdown", {
      pointerType: "touch",
      pointerId: 3,
      clientX: 100,
      clientY: 100,
    });
    env.emitCanvas("pointerdown", {
      pointerType: "touch",
      pointerId: 4,
      clientX: 140,
      clientY: 100,
    });
    env.emitCanvas("pointerup", {
      pointerType: "touch",
      pointerId: 3,
      clientX: 100,
      clientY: 100,
    });
    env.emitCanvas("pointerup", {
      pointerType: "touch",
      pointerId: 4,
      clientX: 140,
      clientY: 100,
    });
    expect(sent.map((e) => [e.kind, e.code, e.pressed])).toEqual([
      [Kind.BUTTON, 2, true],
      [Kind.BUTTON, 2, false],
    ]);

    // 3. Direct touch mode tap moves pointer to exact coordinate and left-clicks.
    input.setTouchMode("direct");
    expect(cursorVisible).toBe(false);
    sent.length = 0;
    env.emitCanvas("pointerdown", {
      pointerType: "touch",
      pointerId: 5,
      clientX: 200,
      clientY: 112.5,
    });
    env.emitCanvas("pointerup", {
      pointerType: "touch",
      pointerId: 5,
      clientX: 200,
      clientY: 112.5,
    });
    expect(sent[0]?.kind).toBe(Kind.POINTER_MOVE);
    expect(sent[0]?.x).toBe(960);
    expect(sent[1]?.kind).toBe(Kind.BUTTON);
    expect(sent[1]?.code).toBe(0);

    // 4. Unicode IME text input vs legacy fallback + sticky Ctrl+C.
    sent.length = 0;
    input.sendText("中文测试", true);
    expect(sent).toEqual([{ kind: Kind.TEXT, text: "中文测试" }]);

    sent.length = 0;
    input.sendText("Ab", false);
    expect(sent.map((e) => [e.kind, e.code, e.pressed])).toEqual([
      [Kind.KEY, 0xa0, true],
      [Kind.KEY, 0x41, true],
      [Kind.KEY, 0x41, false],
      [Kind.KEY, 0xa0, false],
      [Kind.KEY, 0x42, true],
      [Kind.KEY, 0x42, false],
    ]);

    sent.length = 0;
    input.setVirtualModifier("ControlLeft", "oneshot");
    expect(latestSticky).toEqual({ ControlLeft: "oneshot" });
    input.sendText("c", true);
    expect(latestSticky).toEqual({});
    expect(sent.map((e) => [e.kind, e.code, e.pressed])).toEqual([
      [Kind.KEY, 0xa2, true],
      [Kind.KEY, 0x43, true],
      [Kind.KEY, 0x43, false],
      [Kind.KEY, 0xa2, false],
    ]);

    input.dispose();
  } finally {
    env.restore();
  }
});

test("DesktopImeProxy deduplicates compositionend+input, trailing IME updates, and Enter/Tab double delivery", () => {
  let value = "";
  const texts: string[] = [];
  const keys: string[] = [];
  const scheduled = new Map<number, () => void>();
  let nextTimerId = 1;
  const runScheduled = () => {
    for (const [id, cb] of [...scheduled.entries()]) {
      scheduled.delete(id);
      cb();
    }
  };

  const proxy = new DesktopImeProxy({
    readValue: () => value,
    writeValue: (next) => {
      value = next;
    },
    onText: (text) => texts.push(text),
    onTapKey: (code) => keys.push(code),
    scheduleTask: (cb) => {
      const id = nextTimerId++;
      scheduled.set(id, cb);
      return id as unknown as ReturnType<typeof setTimeout>;
    },
    cancelTask: (handle) => {
      scheduled.delete(handle as unknown as number);
    },
  });

  // 1. Desktop Chrome composition: input(isComposing=true) -> compositionend -> deferred flush.
  proxy.handleCompositionStart();
  value = "ni";
  proxy.handleInput({ isComposing: true, inputType: "insertCompositionText" });
  value = "你好";
  proxy.handleInput({ isComposing: true, inputType: "insertCompositionText" });
  proxy.handleCompositionEnd("你好");
  // Must NOT synchronously mutate textarea.value inside compositionend (breaks Android Gboard InputConnection).
  expect(value).toBe("你好");
  runScheduled();
  expect(texts).toEqual(["你好"]);
  expect(value).toBe("");

  // 2. Safari / Android WebView: compositionend followed by insertFromComposition and duplicate input.
  texts.length = 0;
  proxy.handleCompositionStart();
  value = "世界";
  proxy.handleCompositionEnd("世界");
  proxy.handleInput({
    isComposing: false,
    inputType: "insertFromComposition",
  });
  proxy.handleInput({
    isComposing: false,
    inputType: "insertText",
  });
  value = "世界 ";
  proxy.handleInput({ isComposing: false, inputType: "insertText" });
  runScheduled();
  expect(texts).toEqual(["世界", " "]);
  expect(value).toBe("");

  // 3. Compositionend before value updates (preedit -> committed value on trailing input).
  texts.length = 0;
  proxy.handleCompositionStart();
  value = "zh";
  proxy.handleCompositionEnd("中文");
  value = "中文";
  proxy.handleInput({
    isComposing: false,
    inputType: "insertFromComposition",
  });
  runScheduled();
  expect(texts).toEqual(["中文"]);

  // 4. Mobile Enter/Tab keydown followed by textarea newline/tab input must not trigger twice.
  texts.length = 0;
  keys.length = 0;
  proxy.handleKeyDown({ key: "Enter" });
  value = "\n";
  proxy.handleInput({ isComposing: false, inputType: "insertLineBreak" });
  proxy.handleKeyDown({ key: "Tab" });
  value = "\n\t";
  proxy.handleInput({ isComposing: false, inputType: "insertText" });
  runScheduled();
  expect(keys).toEqual(["Enter", "Tab"]);
  expect(texts).toEqual([]);
  expect(value).toBe("");

  // 5. Backspace deleting from un-cleared buffer must not re-send remaining prefix.
  texts.length = 0;
  keys.length = 0;
  value = "a";
  proxy.handleInput({ isComposing: false, inputType: "insertText" });
  value = "ab";
  proxy.handleInput({ isComposing: false, inputType: "insertText" });
  proxy.handleKeyDown({ key: "Backspace" });
  value = "a";
  proxy.handleInput({ isComposing: false, inputType: "deleteContentBackward" });
  runScheduled();
  expect(texts).toEqual(["a", "b"]);
  expect(keys).toEqual(["Backspace"]);
  expect(value).toBe("");

  // 6. Fast back-to-back compositions before deferred clear runs.
  texts.length = 0;
  proxy.handleCompositionStart();
  value = "第一";
  proxy.handleCompositionEnd("第一");
  proxy.handleCompositionStart();
  value = "第一第二";
  proxy.handleCompositionEnd("第二");
  runScheduled();
  expect(texts).toEqual(["第一", "第二"]);
  expect(value).toBe("");

  proxy.reset();
});
