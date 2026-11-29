import type { ultraterimal } from "../../generated/session";

function fnv1a(bytes: Uint8Array): number {
  let hash = 0x811c9dc5;
  for (let i = 0; i < bytes.length; i++) {
    hash ^= bytes[i]!;
    hash = Math.imul(hash, 0x01000193);
  }
  return hash >>> 0;
}

export class DesktopCursorController {
  private cursorShape: ImageData | null = null;
  private cursorShapeHash = 0;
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
    cursor: ultraterimal.wire.CursorUpdate,
    stopped: boolean,
    integer: (raw: number | { toString(): string }, minimum?: number) => number,
  ): void {
    if (!this.writeControl || stopped) return;
    const rgba = cursor.rgba;
    const visibleChanged = this.visible !== cursor.visible;
    this.visible = cursor.visible;

    let shapeChanged = false;
    if (rgba.length) {
      const width = integer(cursor.width, 1);
      const height = integer(cursor.height, 1);
      if (
        width > 1024 ||
        height > 1024 ||
        rgba.length !== width * height * 4 ||
        !Number.isInteger(cursor.hotspotX) ||
        !Number.isInteger(cursor.hotspotY) ||
        cursor.hotspotX < 0 ||
        cursor.hotspotY < 0 ||
        cursor.hotspotX >= width ||
        cursor.hotspotY >= height
      ) {
        throw new Error("Invalid cursor shape");
      }
      const nextHash = fnv1a(rgba);
      if (
        !this.cursorShape ||
        this.cursorShapeHash !== nextHash ||
        this.cursorShape.width !== width ||
        this.cursorShape.height !== height ||
        this.hotspot.x !== cursor.hotspotX ||
        this.hotspot.y !== cursor.hotspotY
      ) {
        if (
          !this.cursorShape ||
          this.cursorShapeHash !== nextHash ||
          this.cursorShape.width !== width ||
          this.cursorShape.height !== height
        ) {
          this.cursorShape = new ImageData(
            new Uint8ClampedArray(rgba),
            width,
            height,
          );
          this.cursorShapeHash = nextHash;
        }
        this.hotspot.x = cursor.hotspotX;
        this.hotspot.y = cursor.hotspotY;
        shapeChanged = true;
      }
    }

    if (visibleChanged || shapeChanged) {
      this.updateLocal(stopped);
    }
  }

  updateLocal(stopped: boolean): void {
    if (!this.writeControl || stopped) return;
    if (!this.visible) {
      if (this.lastAppliedCursor !== "none") {
        this.lastAppliedCursor = "none";
        this.canvas.style.setProperty("--desktop-cursor", "none");
      }
      return;
    }
    const shape = this.cursorShape;
    if (!shape || !this.source.width || !this.source.height) return;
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
    this.lastAppliedCursor = "";
    this.canvas.style.removeProperty("--desktop-cursor");
    this.sourceCanvas = null;
    this.sourceContext = null;
    this.scaledCanvas = null;
    this.scaledContext = null;
  }
}
