import { ultraterimal } from "../../generated/session";
import { asciiKeyStroke, chunkUtf8Text, virtualKey } from "./input.protocol";
import {
  applyTrackpadAcceleration,
  classifyTwoFingerMotion,
  clientToRemotePoint,
  computePinchTransform,
  type DesktopViewportTransform,
  type Point2D,
  type TouchInteractionMode,
} from "./touch_gesture.protocol";

type Input = ultraterimal.wire.IInputEvent;
const Kind = ultraterimal.wire.InputEvent.Kind;
const buttonBits = [1, 4, 2, 8, 16];

export type VirtualModifierState = "off" | "oneshot" | "locked";
export type VirtualModifierSnapshot = Readonly<
  Record<string, "oneshot" | "locked">
>;

export interface DesktopInputCursorAdapter {
  getPosition(): Point2D;
  setPosition(x: number, y: number): void;
  setVisible(visible: boolean): void;
}

export interface DesktopInputOptions {
  cursor?: DesktopInputCursorAdapter;
  touchMode?: TouchInteractionMode;
  canvasLocked?: boolean;
  getViewportTransform?: () => DesktopViewportTransform;
  setViewportTransform?: (next: DesktopViewportTransform) => void;
  getViewportMetrics?: () => {
    viewportRect: DOMRect;
    baseWidth: number;
    baseHeight: number;
  } | null;
  shouldPreserveFocus?: () => boolean;
  onDragHoldChange?: (
    active: boolean,
    clientX?: number,
    clientY?: number,
  ) => void;
  onStickyModifiersChange?: (modifiers: VirtualModifierSnapshot) => void;
}

interface TouchTrack {
  startX: number;
  startY: number;
  currX: number;
  currY: number;
  lastX: number;
  lastY: number;
  lastTime: number;
  startedAt: number;
}

type TouchGestureKind =
  | "none"
  | "trackpad-tap-drag-armed"
  | "trackpad-move"
  | "trackpad-drag"
  | "direct-pending"
  | "direct-drag"
  | "pinch"
  | "scroll"
  | "multi-tap";

// Owns DOM listeners and locally held input for one writable desktop binding.
export class DesktopInput {
  private listeners = new AbortController();
  private heldKeys = new Set<number>();
  private inferredShift = false;
  private buttons = 0;
  private pointer: number | null = null;
  private readonly move = { x: 0, y: 0 };
  private hasMove = false;
  private moveTimer = 0;
  private animation = 0;
  private lastMoveSentAt = 0;
  private wheelRemainder = [0, 0];
  private disposed = false;
  private readonly macKeyboard = /Mac/i.test(navigator.platform);
  private touchMode: TouchInteractionMode;
  private canvasLocked: boolean;
  private readonly activeTouches = new Map<number, TouchTrack>();
  private gestureMaxTouches = 0;
  private gestureKind: TouchGestureKind = "none";
  private longPressTimer = 0;
  private lastTrackpadTap: { time: number; x: number; y: number } | null = null;
  private touchCursorFrac: Point2D | null = null;
  private pinchStartTransform: DesktopViewportTransform = {
    scale: 1,
    panX: 0,
    panY: 0,
  };
  private pinchStartP1: Point2D = { x: 0, y: 0 };
  private pinchStartP2: Point2D = { x: 0, y: 0 };
  private pinchStartDist = 0;
  private pinchStartMid: Point2D = { x: 0, y: 0 };
  private scrollLastMid: Point2D = { x: 0, y: 0 };
  private readonly stickyModifiers = new Map<string, "oneshot" | "locked">();

  constructor(
    private canvas: HTMLCanvasElement,
    private send: (event: Input) => void,
    private source: { width: number; height: number } = canvas,
    private congested: () => boolean = () => false,
    private readonly options: DesktopInputOptions = {},
  ) {
    this.touchMode = options.touchMode ?? "trackpad";
    this.canvasLocked = options.canvasLocked ?? false;
    const listenerOptions = { signal: this.listeners.signal };
    canvas.addEventListener(
      "keydown",
      (event) => this.key(event, true),
      listenerOptions,
    );
    canvas.addEventListener(
      "keyup",
      (event) => this.key(event, false),
      listenerOptions,
    );
    canvas.addEventListener(
      "pointerdown",
      (event) => this.handlePointer(event, "down"),
      listenerOptions,
    );
    canvas.addEventListener(
      "pointermove",
      (event) => this.handlePointer(event, "move"),
      listenerOptions,
    );
    canvas.addEventListener(
      "pointerup",
      (event) => this.handlePointer(event, "up"),
      listenerOptions,
    );
    canvas.addEventListener(
      "pointercancel",
      () => this.release(),
      listenerOptions,
    );
    canvas.addEventListener(
      "lostpointercapture",
      () => {
        if (this.pointer !== null || this.activeTouches.size > 0)
          this.release();
      },
      listenerOptions,
    );
    canvas.addEventListener(
      "blur",
      () => {
        if (!this.options.shouldPreserveFocus?.()) this.release();
      },
      listenerOptions,
    );
    canvas.addEventListener(
      "contextmenu",
      (event) => event.preventDefault(),
      listenerOptions,
    );
    canvas.addEventListener(
      "auxclick",
      (event) => event.preventDefault(),
      listenerOptions,
    );
    canvas.addEventListener("wheel", (event) => this.wheel(event), {
      ...listenerOptions,
      passive: false,
    });
    window.addEventListener("blur", () => this.release(), listenerOptions);
    window.addEventListener("pagehide", () => this.release(), listenerOptions);
    document.addEventListener(
      "visibilitychange",
      () => {
        if (document.hidden) this.release();
      },
      listenerOptions,
    );
    canvas.tabIndex = 0;
    canvas.dataset.control = "ready";
  }
  private focused(): boolean {
    return (
      !this.disposed &&
      document.activeElement === this.canvas &&
      !document.hidden
    );
  }
  shortcut(keys: readonly string[]): boolean {
    if (this.disposed || document.hidden || keys.length < 1 || keys.length > 4)
      return false;
    const codes = keys.map(virtualKey);
    if (codes.some((code) => code === undefined)) return false;
    this.release();
    this.canvas.focus({ preventScroll: true });
    try {
      for (const code of codes) {
        if (code === undefined) continue;
        this.heldKeys.add(code);
        this.send({ kind: Kind.KEY, code, pressed: true });
      }
    } finally {
      for (const code of [...this.heldKeys].reverse()) {
        this.send({ kind: Kind.KEY, code, pressed: false });
        this.heldKeys.delete(code);
      }
    }
    return true;
  }
  secureAttention(): boolean {
    if (this.disposed || document.hidden) return false;
    this.release();
    this.canvas.focus({ preventScroll: true });
    this.send({ kind: Kind.SECURE_ATTENTION });
    return true;
  }
  private key(event: KeyboardEvent, pressed: boolean): void {
    if (!this.focused()) return;
    if (this.macKeyboard) {
      // Command is the editing modifier on macOS. Keep the native Windows
      // shortcuts in shortcut() unchanged, including the explicit Win keys.
      const control = event.code.startsWith("Control");
      const command = event.code.startsWith("Meta");
      if (control || command) {
        event.preventDefault();
        this.flushMove();
        if (command && !pressed) {
          for (const code of this.heldKeys) {
            if (code < 0xa0 || code > 0xa5) this.sendKey(code, false);
          }
        }
        const held = event.ctrlKey || event.metaKey;
        if (held !== this.heldKeys.has(0xa2)) this.sendKey(0xa2, held);
        this.syncShift(event.shiftKey);
        return;
      }
      const held = event.ctrlKey || event.metaKey;
      if (held !== this.heldKeys.has(0xa2)) this.sendKey(0xa2, held);
    }
    const code =
      virtualKey(event.code) ??
      (event.key === "Shift"
        ? event.location === 2
          ? 0xa1
          : 0xa0
        : undefined);
    if (code === undefined) return;
    const shift = code === 0xa0 || code === 0xa1;
    const modifier =
      (code >= 0xa0 && code <= 0xa5) || code === 0x5b || code === 0x5c;
    // Composition owns text, not physical modifiers or already-owned keyups.
    if (event.isComposing && pressed && !modifier) return;
    event.preventDefault();
    if (
      pressed &&
      event.repeat &&
      !this.heldKeys.has(code) &&
      !(this.macKeyboard && event.metaKey)
    )
      return;
    if (
      !pressed &&
      !this.heldKeys.has(code) &&
      (!shift || (!this.heldKeys.has(0xa0) && !this.heldKeys.has(0xa1)))
    )
      return;
    this.flushMove();
    if (shift) {
      if (this.inferredShift) {
        if (!pressed) {
          if (!event.shiftKey) this.syncShift(false);
          return;
        }
        if (code !== 0xa0) this.sendKey(0xa0, false);
        this.inferredShift = false;
      }
      if (pressed || this.heldKeys.has(code)) this.sendKey(code, pressed);
      if (!pressed) this.syncShift(event.shiftKey);
    } else {
      this.syncShift(event.shiftKey);
      this.sendKey(code, pressed);
    }
    // macOS may omit letter keyups while Command is held. Editing chords
    // are discrete presses; release immediately so Command+C/V cannot stick.
    if (this.macKeyboard && event.metaKey && pressed && !modifier)
      this.sendKey(code, false);
  }
  private sendKey(code: number, pressed: boolean): void {
    if (pressed) this.heldKeys.add(code);
    else this.heldKeys.delete(code);
    this.send({ kind: Kind.KEY, code, pressed });
  }
  private syncShift(pressed: boolean): void {
    if (pressed) {
      if (!this.heldKeys.has(0xa0) && !this.heldKeys.has(0xa1)) {
        // A chord carries Shift state even when its initial keydown was lost
        // or happened before focus. Without a side, use the protocol's left
        // Shift; a subsequent identified Shift event takes over ownership.
        this.inferredShift = true;
        this.sendKey(0xa0, true);
      }
    } else {
      for (const code of [0xa0, 0xa1]) {
        if (this.heldKeys.has(code)) this.sendKey(code, false);
      }
      this.inferredShift = false;
    }
  }
  setTouchMode(mode: TouchInteractionMode): void {
    this.touchMode = mode;
    if (mode === "direct") {
      this.touchCursorFrac = null;
      this.options.cursor?.setVisible(false);
    }
  }
  setCanvasLocked(locked: boolean): void {
    this.canvasLocked = locked;
  }
  setVirtualModifier(codeName: string, state: VirtualModifierState): void {
    if (this.disposed || document.hidden) return;
    const code = virtualKey(codeName);
    if (code === undefined) return;
    if (state === "off") {
      this.stickyModifiers.delete(codeName);
      if (this.heldKeys.has(code)) this.sendKey(code, false);
    } else {
      this.stickyModifiers.set(codeName, state);
      if (!this.heldKeys.has(code)) this.sendKey(code, true);
    }
    this.notifyStickyModifiers();
  }
  tapVirtualKey(codeName: string): boolean {
    if (this.disposed || document.hidden) return false;
    const code = virtualKey(codeName);
    if (code === undefined) return false;
    this.flushMove();
    this.send({ kind: Kind.KEY, code, pressed: true });
    this.send({ kind: Kind.KEY, code, pressed: false });
    this.releaseOneShotModifiers();
    return true;
  }
  sendText(text: string, supportsUnicodeText: boolean): boolean {
    if (this.disposed || document.hidden || !text) return false;
    this.flushMove();
    const hasNonShiftModifier = [...this.stickyModifiers.keys()].some(
      (name) => name !== "ShiftLeft" && name !== "ShiftRight",
    );
    if (hasNonShiftModifier && text.length === 1) {
      const stroke = asciiKeyStroke(text);
      if (stroke) {
        this.sendAsciiStroke(stroke);
        this.releaseOneShotModifiers();
        return true;
      }
    }
    if (supportsUnicodeText) {
      if (this.stickyModifiers.size > 0) this.releaseOneShotModifiers();
      const chunks = chunkUtf8Text(text, 512);
      for (const chunk of chunks) {
        this.send({ kind: Kind.TEXT, text: chunk });
      }
      return chunks.length > 0;
    }
    let sentAny = false;
    for (const ch of text) {
      const stroke = asciiKeyStroke(ch);
      if (!stroke) continue;
      this.sendAsciiStroke(stroke);
      sentAny = true;
    }
    this.releaseOneShotModifiers();
    return sentAny;
  }
  private sendAsciiStroke(stroke: { code: number; shift: boolean }): void {
    const needsTempShift =
      stroke.shift && !this.heldKeys.has(0xa0) && !this.heldKeys.has(0xa1);
    if (needsTempShift) this.sendKey(0xa0, true);
    this.send({ kind: Kind.KEY, code: stroke.code, pressed: true });
    this.send({ kind: Kind.KEY, code: stroke.code, pressed: false });
    if (needsTempShift) this.sendKey(0xa0, false);
  }
  private releaseOneShotModifiers(): void {
    let changed = false;
    for (const [codeName, mode] of [...this.stickyModifiers.entries()]) {
      if (mode !== "oneshot") continue;
      this.stickyModifiers.delete(codeName);
      const code = virtualKey(codeName);
      if (code !== undefined && this.heldKeys.has(code)) {
        this.sendKey(code, false);
      }
      changed = true;
    }
    if (changed) this.notifyStickyModifiers();
  }
  private notifyStickyModifiers(): void {
    if (!this.options.onStickyModifiersChange) return;
    const snapshot: Record<string, "oneshot" | "locked"> = {};
    for (const [key, value] of this.stickyModifiers) snapshot[key] = value;
    this.options.onStickyModifiersChange(snapshot);
  }
  private handlePointer(
    event: PointerEvent,
    phase: "down" | "move" | "up",
  ): void {
    if (this.disposed) return;
    if (event.pointerType === "mouse") {
      this.options.cursor?.setVisible(false);
      this.point(event, phase === "down");
      return;
    }
    this.touchPoint(event, phase);
  }
  private touchPoint(event: PointerEvent, phase: "down" | "move" | "up"): void {
    if (this.disposed || document.hidden) return;
    if (this.source.width <= 0 || this.source.height <= 0) return;
    event.preventDefault();
    const now = performance.now();
    if (phase === "down") {
      if (
        !this.options.shouldPreserveFocus?.() &&
        document.activeElement !== this.canvas
      ) {
        this.canvas.focus({ preventScroll: true });
      }
      this.activeTouches.set(event.pointerId, {
        startX: event.clientX,
        startY: event.clientY,
        currX: event.clientX,
        currY: event.clientY,
        lastX: event.clientX,
        lastY: event.clientY,
        lastTime: now,
        startedAt: now,
      });
      try {
        this.canvas.setPointerCapture?.(event.pointerId);
      } catch {
        // Ignore environments without pointer capture support.
      }
      this.gestureMaxTouches = Math.max(
        this.gestureMaxTouches,
        this.activeTouches.size,
      );
      if (this.activeTouches.size === 1 && this.gestureMaxTouches === 1) {
        this.clearLongPressTimer();
        if (this.touchMode === "trackpad") {
          this.options.cursor?.setVisible(true);
          if (!this.touchCursorFrac) {
            this.touchCursorFrac = this.options.cursor?.getPosition() ?? {
              x: Math.floor(this.source.width / 2),
              y: Math.floor(this.source.height / 2),
            };
          }
          const tap = this.lastTrackpadTap;
          if (
            tap &&
            now - tap.time <= 280 &&
            Math.hypot(event.clientX - tap.x, event.clientY - tap.y) <= 28
          ) {
            this.lastTrackpadTap = null;
            this.gestureKind = "trackpad-tap-drag-armed";
            return;
          }
          this.gestureKind = "none";
          this.longPressTimer = window.setTimeout(() => {
            this.longPressTimer = 0;
            const current = this.activeTouches.get(event.pointerId);
            if (
              this.disposed ||
              !current ||
              this.activeTouches.size !== 1 ||
              this.gestureMaxTouches !== 1 ||
              this.gestureKind !== "none"
            )
              return;
            this.gestureKind = "trackpad-drag";
            this.beginTouchLeftDrag(current.currX, current.currY);
            globalThis.navigator?.vibrate?.(12);
          }, 420);
        } else {
          this.gestureKind = "direct-pending";
          this.longPressTimer = window.setTimeout(() => {
            this.longPressTimer = 0;
            const current = this.activeTouches.get(event.pointerId);
            if (
              this.disposed ||
              !current ||
              this.activeTouches.size !== 1 ||
              this.gestureMaxTouches !== 1 ||
              this.gestureKind !== "direct-pending"
            )
              return;
            const bounds = this.canvas.getBoundingClientRect();
            const pt = clientToRemotePoint(
              current.currX,
              current.currY,
              bounds,
              this.source.width,
              this.source.height,
            );
            this.queueTouchMove(pt.x, pt.y, true);
            this.sendTouchClick(2);
            this.gestureKind = "multi-tap";
            globalThis.navigator?.vibrate?.(15);
          }, 450);
        }
      } else if (this.activeTouches.size === 2) {
        this.clearLongPressTimer();
        this.releaseTouchLeftDrag();
        const [first, second] = [...this.activeTouches.values()];
        if (first && second) {
          this.pinchStartP1 = { x: first.currX, y: first.currY };
          this.pinchStartP2 = { x: second.currX, y: second.currY };
          this.pinchStartDist = Math.hypot(
            second.currX - first.currX,
            second.currY - first.currY,
          );
          this.pinchStartMid = {
            x: (first.currX + second.currX) / 2,
            y: (first.currY + second.currY) / 2,
          };
          this.scrollLastMid = { ...this.pinchStartMid };
          this.pinchStartTransform = this.options.getViewportTransform?.() ?? {
            scale: 1,
            panX: 0,
            panY: 0,
          };
          this.gestureKind = "multi-tap";
        }
      } else if (this.activeTouches.size >= 3) {
        this.clearLongPressTimer();
        this.releaseTouchLeftDrag();
        this.gestureKind = "multi-tap";
      }
      return;
    }

    const track = this.activeTouches.get(event.pointerId);
    if (!track) return;

    if (phase === "move") {
      const dx = event.clientX - track.lastX;
      const dy = event.clientY - track.lastY;
      const dt = now - track.lastTime;
      track.currX = event.clientX;
      track.currY = event.clientY;
      track.lastX = event.clientX;
      track.lastY = event.clientY;
      track.lastTime = now;
      const distFromStart = Math.hypot(
        track.currX - track.startX,
        track.currY - track.startY,
      );

      if (this.activeTouches.size === 1 && this.gestureMaxTouches === 1) {
        if (this.touchMode === "trackpad") {
          if (
            this.gestureKind === "trackpad-tap-drag-armed" &&
            distFromStart >= 5
          ) {
            this.gestureKind = "trackpad-drag";
            this.beginTouchLeftDrag(event.clientX, event.clientY);
          } else if (this.gestureKind === "none" && distFromStart >= 5) {
            this.clearLongPressTimer();
            this.gestureKind = "trackpad-move";
          }
          if (
            this.gestureKind === "trackpad-move" ||
            this.gestureKind === "trackpad-drag"
          ) {
            const bounds = this.canvas.getBoundingClientRect();
            if (bounds.width > 0 && bounds.height > 0) {
              const accel = applyTrackpadAcceleration(dx, dy, dt);
              const scaleX = this.source.width / bounds.width;
              const scaleY = this.source.height / bounds.height;
              const current = this.touchCursorFrac ??
                this.options.cursor?.getPosition() ?? {
                  x: Math.floor(this.source.width / 2),
                  y: Math.floor(this.source.height / 2),
                };
              const nextX = Math.max(
                0,
                Math.min(this.source.width - 1, current.x + accel.x * scaleX),
              );
              const nextY = Math.max(
                0,
                Math.min(this.source.height - 1, current.y + accel.y * scaleY),
              );
              this.touchCursorFrac = { x: nextX, y: nextY };
              this.options.cursor?.setVisible(true);
              this.queueTouchMove(Math.round(nextX), Math.round(nextY), false);
            }
            if (this.gestureKind === "trackpad-drag") {
              this.options.onDragHoldChange?.(
                true,
                event.clientX,
                event.clientY,
              );
            }
          }
        } else {
          if (this.gestureKind === "direct-pending" && distFromStart >= 8) {
            this.clearLongPressTimer();
            this.gestureKind = "direct-drag";
            const bounds = this.canvas.getBoundingClientRect();
            const startRemote = clientToRemotePoint(
              track.startX,
              track.startY,
              bounds,
              this.source.width,
              this.source.height,
            );
            this.touchCursorFrac = startRemote;
            this.queueTouchMove(startRemote.x, startRemote.y, true);
            this.beginTouchLeftDrag(event.clientX, event.clientY);
          }
          if (this.gestureKind === "direct-drag") {
            const bounds = this.canvas.getBoundingClientRect();
            const remote = clientToRemotePoint(
              event.clientX,
              event.clientY,
              bounds,
              this.source.width,
              this.source.height,
            );
            this.touchCursorFrac = remote;
            this.queueTouchMove(remote.x, remote.y, false);
            this.options.onDragHoldChange?.(true, event.clientX, event.clientY);
          }
        }
      } else if (
        this.activeTouches.size === 2 &&
        this.gestureMaxTouches === 2
      ) {
        const [first, second] = [...this.activeTouches.values()];
        if (!first || !second) return;
        const p1 = { x: first.currX, y: first.currY };
        const p2 = { x: second.currX, y: second.currY };
        if (this.gestureKind === "multi-tap") {
          const detected = classifyTwoFingerMotion(
            this.pinchStartP1,
            this.pinchStartP2,
            p1,
            p2,
            this.pinchStartTransform.scale > 1.001,
            this.canvasLocked,
          );
          if (detected === "pinch") {
            this.gestureKind = "pinch";
          } else if (detected === "scroll") {
            this.gestureKind = "scroll";
            this.scrollLastMid = {
              x: (p1.x + p2.x) / 2,
              y: (p1.y + p2.y) / 2,
            };
          }
        }
        if (this.gestureKind === "pinch") {
          const currDist = Math.hypot(p2.x - p1.x, p2.y - p1.y);
          const currMid = { x: (p1.x + p2.x) / 2, y: (p1.y + p2.y) / 2 };
          const scaleRatio =
            this.pinchStartDist > 0 ? currDist / this.pinchStartDist : 1;
          const metrics = this.options.getViewportMetrics?.();
          if (metrics) {
            const next = computePinchTransform(
              this.pinchStartTransform,
              this.pinchStartMid,
              currMid,
              scaleRatio,
              metrics.viewportRect,
              metrics.baseWidth,
              metrics.baseHeight,
            );
            this.options.setViewportTransform?.(next);
          }
        } else if (this.gestureKind === "scroll") {
          const currMid = { x: (p1.x + p2.x) / 2, y: (p1.y + p2.y) / 2 };
          const midDx = currMid.x - this.scrollLastMid.x;
          const midDy = currMid.y - this.scrollLastMid.y;
          this.scrollLastMid = currMid;
          this.sendWheelDeltas(midDy * 2.5, -midDx * 2.5);
        }
      }
      return;
    }

    // phase === "up"
    this.activeTouches.delete(event.pointerId);
    try {
      if (this.canvas.hasPointerCapture?.(event.pointerId)) {
        this.canvas.releasePointerCapture(event.pointerId);
      }
    } catch {
      // Ignore missing pointer capture.
    }
    this.clearLongPressTimer();

    if (this.activeTouches.size > 0) return;

    const elapsed = now - track.startedAt;
    if (
      this.gestureKind === "trackpad-drag" ||
      this.gestureKind === "direct-drag"
    ) {
      this.releaseTouchLeftDrag();
    } else if (
      this.gestureMaxTouches === 1 &&
      (this.gestureKind === "none" ||
        this.gestureKind === "trackpad-tap-drag-armed" ||
        this.gestureKind === "direct-pending") &&
      elapsed < 280
    ) {
      if (this.touchMode === "direct") {
        const bounds = this.canvas.getBoundingClientRect();
        const pt = clientToRemotePoint(
          track.currX,
          track.currY,
          bounds,
          this.source.width,
          this.source.height,
        );
        this.touchCursorFrac = pt;
        this.queueTouchMove(pt.x, pt.y, true);
      } else {
        this.flushMove();
      }
      this.sendTouchClick(0);
      if (this.touchMode === "trackpad") {
        this.lastTrackpadTap = {
          time: now,
          x: track.currX,
          y: track.currY,
        };
      }
    } else if (
      this.gestureMaxTouches === 2 &&
      this.gestureKind === "multi-tap" &&
      elapsed < 300
    ) {
      if (this.touchMode === "direct") {
        const bounds = this.canvas.getBoundingClientRect();
        const midX = (this.pinchStartP1.x + this.pinchStartP2.x) / 2;
        const midY = (this.pinchStartP1.y + this.pinchStartP2.y) / 2;
        const pt = clientToRemotePoint(
          midX,
          midY,
          bounds,
          this.source.width,
          this.source.height,
        );
        this.queueTouchMove(pt.x, pt.y, true);
      } else {
        this.flushMove();
      }
      this.sendTouchClick(2);
    } else if (
      this.gestureMaxTouches === 3 &&
      this.gestureKind === "multi-tap" &&
      elapsed < 320
    ) {
      this.flushMove();
      this.sendTouchClick(1);
    }
    this.gestureMaxTouches = 0;
    this.gestureKind = "none";
  }
  private beginTouchLeftDrag(clientX: number, clientY: number): void {
    this.flushMove();
    if (!(this.buttons & 1)) {
      this.buttons |= 1;
      this.send({ kind: Kind.BUTTON, code: 0, pressed: true });
    }
    this.options.onDragHoldChange?.(true, clientX, clientY);
  }
  private releaseTouchLeftDrag(): void {
    this.options.onDragHoldChange?.(false);
    if (this.buttons & 1) {
      this.flushMove();
      this.buttons &= ~1;
      this.send({ kind: Kind.BUTTON, code: 0, pressed: false });
    }
  }
  private sendTouchClick(code: number): void {
    this.flushMove();
    this.send({ kind: Kind.BUTTON, code, pressed: true });
    this.send({ kind: Kind.BUTTON, code, pressed: false });
    this.releaseOneShotModifiers();
  }
  private queueTouchMove(x: number, y: number, immediate: boolean): void {
    this.move.x = Math.max(0, Math.min(this.source.width - 1, x));
    this.move.y = Math.max(0, Math.min(this.source.height - 1, y));
    this.hasMove = true;
    this.options.cursor?.setPosition(this.move.x, this.move.y);
    if (immediate) {
      this.flushMove();
      return;
    }
    this.scheduleMoveFlush();
  }
  private scheduleMoveFlush(): void {
    if (this.moveTimer || this.animation) return;
    // Cap pointer-move cadence to ~60 Hz (16 ms) even on high-refresh displays
    // since the local cursor is rendered immediately; discrete input still flushes at once.
    const elapsed = performance.now() - this.lastMoveSentAt;
    if (this.congested() || elapsed < 16)
      this.moveTimer = window.setTimeout(
        () => this.flushMove(),
        this.congested() ? 16 : Math.max(1, Math.ceil(16 - elapsed)),
      );
    else this.animation = requestAnimationFrame(() => this.flushMove());
  }
  private clearLongPressTimer(): void {
    if (this.longPressTimer) {
      clearTimeout(this.longPressTimer);
      this.longPressTimer = 0;
    }
  }
  private sendWheelDeltas(vertical: number, horizontal: number): void {
    this.flushMove();
    const values = [vertical, horizontal];
    for (let code = 0; code < 2; code++) {
      const delta = values[code] ?? 0;
      const accumulated =
        (this.wheelRemainder[code] ?? 0) +
        Math.max(-12000, Math.min(12000, delta));
      const wheelDelta = Math.trunc(accumulated);
      this.wheelRemainder[code] = accumulated - wheelDelta;
      if (wheelDelta) this.send({ kind: Kind.WHEEL, code, wheelDelta });
    }
  }
  private point(event: PointerEvent, down: boolean): void {
    if (this.disposed || event.pointerType !== "mouse") return;
    if (down) this.canvas.focus({ preventScroll: true });
    if (
      !this.focused() ||
      (this.pointer !== null && event.pointerId !== this.pointer)
    )
      return;
    const bounds = this.canvas.getBoundingClientRect();
    if (!bounds.width || !bounds.height) return;
    event.preventDefault();
    this.move.x = Math.max(
      0,
      Math.min(
        this.source.width - 1,
        Math.floor(
          ((event.clientX - bounds.left) * this.source.width) / bounds.width,
        ),
      ),
    );
    this.move.y = Math.max(
      0,
      Math.min(
        this.source.height - 1,
        Math.floor(
          ((event.clientY - bounds.top) * this.source.height) / bounds.height,
        ),
      ),
    );
    this.hasMove = true;
    // Pointer events report chorded mouse button transitions through `buttons`.
    // Never adopt a drag started outside this canvas.
    const next = down || this.pointer !== null ? event.buttons & 31 : 0;
    if (down && this.pointer === null) {
      this.pointer = event.pointerId;
      this.canvas.setPointerCapture(event.pointerId);
    }
    if (next !== this.buttons) {
      this.flushMove();
      const previous = this.buttons;
      this.buttons = next;
      for (let code = 0; code < buttonBits.length; code++) {
        const bit = buttonBits[code]!;
        if ((previous & bit) !== (next & bit))
          this.send({ kind: Kind.BUTTON, code, pressed: !!(next & bit) });
      }
    } else {
      this.scheduleMoveFlush();
    }
    if (!next && this.pointer !== null) {
      const pointer = this.pointer;
      this.pointer = null;
      if (this.canvas.hasPointerCapture(pointer))
        this.canvas.releasePointerCapture(pointer);
    }
  }
  private flushMove(): void {
    if (this.animation) cancelAnimationFrame(this.animation);
    this.animation = 0;
    if (this.moveTimer) clearTimeout(this.moveTimer);
    this.moveTimer = 0;
    if (this.hasMove && !this.disposed) {
      this.hasMove = false;
      this.lastMoveSentAt = performance.now();
      this.send({
        kind: Kind.POINTER_MOVE,
        x: this.move.x,
        y: this.move.y,
      });
    } else {
      this.hasMove = false;
    }
  }
  private wheel(event: WheelEvent): void {
    if (!this.focused()) return;
    event.preventDefault();
    const scale =
      event.deltaMode === WheelEvent.DOM_DELTA_LINE
        ? 40
        : event.deltaMode === WheelEvent.DOM_DELTA_PAGE
          ? 120
          : 1;
    this.sendWheelDeltas(-event.deltaY * scale, event.deltaX * scale);
  }
  release(): void {
    if (this.disposed) return;
    this.clearLongPressTimer();
    this.options.onDragHoldChange?.(false);
    const held = this.heldKeys.size > 0 || this.buttons !== 0;
    this.heldKeys.clear();
    if (this.stickyModifiers.size > 0) {
      this.stickyModifiers.clear();
      this.notifyStickyModifiers();
    }
    this.inferredShift = false;
    this.buttons = 0;
    this.hasMove = false;
    this.wheelRemainder[0] = 0;
    this.wheelRemainder[1] = 0;
    this.gestureMaxTouches = 0;
    this.gestureKind = "none";
    for (const pointerId of this.activeTouches.keys()) {
      try {
        if (this.canvas.hasPointerCapture?.(pointerId))
          this.canvas.releasePointerCapture(pointerId);
      } catch {
        // Ignore missing pointer capture.
      }
    }
    this.activeTouches.clear();
    if (this.animation) cancelAnimationFrame(this.animation);
    this.animation = 0;
    if (this.moveTimer) clearTimeout(this.moveTimer);
    this.moveTimer = 0;
    const pointer = this.pointer;
    this.pointer = null;
    if (held) this.send({ kind: Kind.RELEASE_ALL });
    if (pointer !== null && this.canvas.hasPointerCapture(pointer))
      this.canvas.releasePointerCapture(pointer);
  }
  dispose(): void {
    if (this.disposed) return;
    this.release();
    this.disposed = true;
    this.listeners.abort();
    this.canvas.tabIndex = -1;
    delete this.canvas.dataset.control;
  }
}
