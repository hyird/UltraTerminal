import type { ultraterimal } from "../../generated/session";
import { wireInteger } from "./desktop.protocol";

function fnv1a64(bytes: Uint8Array): string {
  let lo = 0x811c9dc5;
  let hi = 0x9e3779b9;
  for (let i = 0; i < bytes.length; i++) {
    const b = bytes[i] ?? 0;
    lo ^= b;
    lo = Math.imul(lo, 0x01000193);
    hi ^= b ^ (i & 0xff);
    hi = Math.imul(hi, 0x01000193);
  }
  return `${(hi >>> 0).toString(16).padStart(8, "0")}${(lo >>> 0).toString(16).padStart(8, "0")}`;
}

function bytesEqual(a: Uint8ClampedArray, b: Uint8Array): boolean {
  if (a.length !== b.length) return false;
  for (let i = 0; i < a.length; i++) {
    if (a[i] !== b[i]) return false;
  }
  return true;
}

function hasVisiblePixels(rgba: Uint8Array): boolean {
  for (let alpha = 3; alpha < rgba.length; alpha += 4) {
    if (rgba[alpha] !== 0) return true;
  }
  return false;
}

export class DesktopCursorController {
  private cursorShape: ImageData | null = null;
  private cursorShapeHash = "";
  private hotspot = { x: 0, y: 0 };
  private visible = false;
  private lastAppliedCursor = "";
  private sourceCanvas: HTMLCanvasElement | null = null;
  private sourceContext: CanvasRenderingContext2D | null = null;
  private scaledCanvas: HTMLCanvasElement | null = null;
  private scaledContext: CanvasRenderingContext2D | null = null;
  private readonly cursorDataUrlCache = new Map<string, string>();

  constructor(
    private readonly canvas: HTMLCanvasElement,
    private readonly source: {
      readonly width: number;
      readonly height: number;
    },
    private readonly writeControl: boolean,
  ) {}

  applyUpdate(
    cursor: ultraterimal.wire.ICursorUpdate,
    stopped: boolean,
    integer: (
      raw: number | { toString(): string } | null | undefined,
      minimum?: number,
    ) => number = wireInteger,
  ): void {
    if (!this.writeControl || stopped) return;
    const rgba = cursor.rgba ?? new Uint8Array(0);
    const nextVisible = !!cursor.visible;
    const visibleChanged = this.visible !== nextVisible;
    this.visible = nextVisible;

    let shapeChanged = false;
    if (rgba.length) {
      const width = integer(cursor.width ?? 0, 1);
      const height = integer(cursor.height ?? 0, 1);
      const hotspotX = cursor.hotspotX ?? 0;
      const hotspotY = cursor.hotspotY ?? 0;
      if (
        width > 1024 ||
        height > 1024 ||
        rgba.length !== width * height * 4 ||
        !Number.isInteger(hotspotX) ||
        !Number.isInteger(hotspotY) ||
        hotspotX < 0 ||
        hotspotY < 0 ||
        hotspotX >= width ||
        hotspotY >= height
      ) {
        throw new Error("Invalid cursor shape");
      }
      const nextHash = fnv1a64(rgba);
      const pixelsChanged =
        !this.cursorShape ||
        this.cursorShapeHash !== nextHash ||
        this.cursorShape.width !== width ||
        this.cursorShape.height !== height ||
        !bytesEqual(this.cursorShape.data, rgba);
      if (
        pixelsChanged ||
        this.hotspot.x !== hotspotX ||
        this.hotspot.y !== hotspotY
      ) {
        if (pixelsChanged) {
          this.cursorShape = hasVisiblePixels(rgba)
            ? new ImageData(new Uint8ClampedArray(rgba), width, height)
            : null;
          this.cursorShapeHash = nextHash;
        }
        this.hotspot.x = hotspotX;
        this.hotspot.y = hotspotY;
        shapeChanged = true;
      }
    }

    if (visibleChanged || shapeChanged) {
      this.updateLocal(stopped);
    }
  }

  updateLocal(stopped: boolean): void {
    if (!this.writeControl || stopped) return;
    const shape = this.cursorShape;
    if (!this.visible || !shape) {
      if (this.lastAppliedCursor) {
        this.canvas.style.removeProperty("--desktop-cursor");
        this.lastAppliedCursor = "";
      }
      return;
    }
    if (!this.source.width || !this.source.height) return;
    const bounds = this.canvas.getBoundingClientRect();
    let scaleX = bounds.width / this.source.width;
    let scaleY = bounds.height / this.source.height;
    if (scaleX <= 0 || scaleY <= 0) return;
    const limit = Math.min(
      1,
      128 / (shape.width * scaleX),
      128 / (shape.height * scaleY),
    );
    scaleX *= limit;
    scaleY *= limit;
    const renderedWidth = Math.max(1, Math.round(shape.width * scaleX));
    const renderedHeight = Math.max(1, Math.round(shape.height * scaleY));
    const x = Math.min(renderedWidth - 1, Math.round(this.hotspot.x * scaleX));
    const y = Math.min(renderedHeight - 1, Math.round(this.hotspot.y * scaleY));
    const cacheKey = `${shape.width}x${shape.height}->${renderedWidth}x${renderedHeight}@${x},${y}#${this.cursorShapeHash}`;
    let dataUrl = this.cursorDataUrlCache.get(cacheKey);
    if (!dataUrl) {
      if (!this.sourceCanvas) {
        this.sourceCanvas = document.createElement("canvas");
        this.sourceContext = this.sourceCanvas.getContext("2d");
      }
      if (!this.scaledCanvas) {
        this.scaledCanvas = document.createElement("canvas");
        this.scaledContext = this.scaledCanvas.getContext("2d");
      }
      if (this.sourceCanvas.width !== shape.width)
        this.sourceCanvas.width = shape.width;
      if (this.sourceCanvas.height !== shape.height)
        this.sourceCanvas.height = shape.height;
      this.sourceContext?.putImageData(shape, 0, 0);

      if (this.scaledCanvas.width !== renderedWidth)
        this.scaledCanvas.width = renderedWidth;
      if (this.scaledCanvas.height !== renderedHeight)
        this.scaledCanvas.height = renderedHeight;
      this.scaledContext?.clearRect(0, 0, renderedWidth, renderedHeight);
      this.scaledContext?.drawImage(
        this.sourceCanvas,
        0,
        0,
        renderedWidth,
        renderedHeight,
      );
      dataUrl = this.scaledCanvas.toDataURL();
      if (this.cursorDataUrlCache.size >= 16) {
        const oldest = this.cursorDataUrlCache.keys().next().value;
        if (oldest !== undefined) this.cursorDataUrlCache.delete(oldest);
      }
      this.cursorDataUrlCache.set(cacheKey, dataUrl);
    }
    const cssCursor = `url("${dataUrl}") ${x} ${y}, default`;
    if (cssCursor !== this.lastAppliedCursor) {
      this.lastAppliedCursor = cssCursor;
      this.canvas.style.setProperty("--desktop-cursor", cssCursor);
    }
  }

  clear(): void {
    this.cursorDataUrlCache.clear();
    this.cursorShape = null;
    this.cursorShapeHash = "";
    this.visible = false;
    this.lastAppliedCursor = "";
    this.canvas.style.removeProperty("--desktop-cursor");
    this.sourceCanvas = null;
    this.sourceContext = null;
    this.scaledCanvas = null;
    this.scaledContext = null;
  }
}
