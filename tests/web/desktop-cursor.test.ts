import { expect, test } from "bun:test";
import { DesktopCursorController } from "../../web/src/sessions/desktop/desktop_cursor.session";

function cursorHarness() {
  const globals = new Map<string, PropertyDescriptor | undefined>();
  const replace = (name: string, value: unknown) => {
    globals.set(name, Object.getOwnPropertyDescriptor(globalThis, name));
    Object.defineProperty(globalThis, name, {
      value,
      configurable: true,
      writable: true,
    });
  };

  class MockImageData {
    constructor(
      public readonly data: Uint8ClampedArray,
      public readonly width: number,
      public readonly height: number,
    ) {}
  }

  let dataUrlIndex = 0;
  replace("ImageData", MockImageData);
  replace("document", {
    createElement() {
      return {
        width: 0,
        height: 0,
        getContext() {
          return {
            putImageData() {},
            clearRect() {},
            drawImage() {},
          };
        },
        toDataURL() {
          return `data:image/png;base64,cursor-${++dataUrlIndex}`;
        },
      };
    },
  });

  const styleProperties = new Map<string, string>();
  const canvas = {
    style: {
      setProperty(name: string, value: string) {
        styleProperties.set(name, value);
      },
      removeProperty(name: string) {
        styleProperties.delete(name);
      },
    },
    getBoundingClientRect() {
      return { width: 1920, height: 1080 };
    },
  } as unknown as HTMLCanvasElement;

  return {
    canvas,
    styleProperties,
    get renderCount() {
      return dataUrlIndex;
    },
    restore() {
      for (const [name, descriptor] of globals) {
        if (descriptor) Object.defineProperty(globalThis, name, descriptor);
        else Reflect.deleteProperty(globalThis, name);
      }
    },
  };
}

test("DesktopCursorController falls back to the default arrow whenever the remote cursor is unavailable", () => {
  const h = cursorHarness();
  try {
    const controller = new DesktopCursorController(
      h.canvas,
      { width: 1920, height: 1080 },
      true,
    );

    controller.applyUpdate({ visible: false }, false);
    controller.applyUpdate({ visible: false }, false);
    expect(h.styleProperties.has("--desktop-cursor")).toBe(false);

    controller.applyUpdate({ visible: true }, false);
    expect(h.styleProperties.has("--desktop-cursor")).toBe(false);

    const rgbaA = new Uint8Array(16);
    rgbaA.fill(0xff);
    controller.applyUpdate(
      {
        visible: true,
        width: 2,
        height: 2,
        hotspotX: 1,
        hotspotY: 1,
        rgba: rgbaA,
      },
      false,
    );
    const firstCursor = h.styleProperties.get("--desktop-cursor");
    expect(firstCursor).toContain("cursor-1");
    expect(h.renderCount).toBe(1);

    controller.applyUpdate({ visible: false }, false);
    expect(h.styleProperties.has("--desktop-cursor")).toBe(false);
    controller.applyUpdate({ visible: true, x: 10, y: 20 }, false);
    expect(h.styleProperties.get("--desktop-cursor")).toBe(firstCursor);
    expect(h.renderCount).toBe(1);

    // Identical cursor bytes + hotspot hit the cache without re-rendering.
    controller.applyUpdate(
      {
        visible: true,
        width: 2,
        height: 2,
        hotspotX: 1,
        hotspotY: 1,
        rgba: new Uint8Array(rgbaA),
      },
      false,
    );
    expect(h.renderCount).toBe(1);

    // Distinct pixels with identical dimensions render a fresh data URL.
    const rgbaB = new Uint8Array(rgbaA.length);
    rgbaB[15] = 0x80;
    controller.applyUpdate(
      {
        visible: true,
        width: 2,
        height: 2,
        hotspotX: 1,
        hotspotY: 1,
        rgba: rgbaB,
      },
      false,
    );
    expect(h.renderCount).toBe(2);
    expect(h.styleProperties.get("--desktop-cursor")).toContain("cursor-2");

    controller.applyUpdate(
      {
        visible: true,
        width: 1,
        height: 1,
        rgba: new Uint8Array([255, 255, 255, 0]),
      },
      false,
    );
    expect(h.styleProperties.has("--desktop-cursor")).toBe(false);
    controller.applyUpdate({ visible: true, x: 30, y: 40 }, false);
    expect(h.styleProperties.has("--desktop-cursor")).toBe(false);
    expect(h.renderCount).toBe(2);

    controller.applyUpdate(
      {
        visible: true,
        width: 2,
        height: 2,
        hotspotX: 1,
        hotspotY: 1,
        rgba: rgbaB,
      },
      false,
    );
    expect(h.styleProperties.get("--desktop-cursor")).toContain("cursor-2");
    expect(h.renderCount).toBe(2);

    controller.clear();
    expect(h.styleProperties.has("--desktop-cursor")).toBe(false);
    controller.applyUpdate({ visible: false }, false);
    expect(h.styleProperties.has("--desktop-cursor")).toBe(false);
  } finally {
    h.restore();
  }
});
