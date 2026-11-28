import type { ultraterimal } from "../../generated/session";

export class DesktopCursorController {
  private cursorShape: ImageData | null = null;
  private cursorShapeVersion = 0;
  private hotspot = { x: 0, y: 0 };
  private cursor = { x: 0, y: 0, visible: false };
  private drawnCursor: { x: number; y: number; shape: ImageData } | null = null;
  private readonly cursorDataUrlCache = new Map<string, string>();

  constructor(
    private readonly canvas: HTMLCanvasElement,
    private readonly cursorContext: CanvasRenderingContext2D,
    private readonly overlay: HTMLCanvasElement,
    private readonly writeControl: boolean,
  ) {}

  applyUpdate(
    cursor: ultraterimal.wire.CursorUpdate,
    stopped: boolean,
    integer: (raw: number | { toString(): string }, minimum?: number) => number,
  ): void {
    const rgba = cursor.rgba;
    this.cursor = { x: cursor.x, y: cursor.y, visible: cursor.visible };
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
      this.cursorShape = new ImageData(
        new Uint8ClampedArray(rgba),
        width,
        height,
      );
      this.cursorShapeVersion++;
      this.hotspot = { x: cursor.hotspotX, y: cursor.hotspotY };
    }
    this.updateLocal(stopped);
    this.draw();
  }

  resetDrawn(): void {
    this.drawnCursor = null;
  }

  draw(): void {
    const shape =
      !this.writeControl && this.cursor.visible ? this.cursorShape : null;
    const x = this.cursor.x - this.hotspot.x;
    const y = this.cursor.y - this.hotspot.y;
    const previous = this.drawnCursor;
    if (
      previous &&
      previous.shape === shape &&
      previous.x === x &&
      previous.y === y
    )
      return;
    if (previous) {
      this.cursorContext.clearRect(
        previous.x,
        previous.y,
        previous.shape.width,
        previous.shape.height,
      );
      this.drawnCursor = null;
    }
    if (!shape) return;
    this.cursorContext.putImageData(shape, x, y);
    this.drawnCursor = { x, y, shape };
  }

  updateLocal(stopped: boolean): void {
    if (!this.writeControl || stopped) return;
    if (!this.cursor.visible) {
      this.canvas.style.setProperty("--desktop-cursor", "none");
      return;
    }
    if (!this.cursorShape) return;
    const shape = this.cursorShape;
    const bounds = this.canvas.getBoundingClientRect();
    let scaleX = bounds.width / this.overlay.width;
    let scaleY = bounds.height / this.overlay.height;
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
    const cacheKey = `${shape.width}x${shape.height}->${renderedWidth}x${renderedHeight}@${x},${y}#${this.cursorShapeVersion}`;
    let cssCursor = this.cursorDataUrlCache.get(cacheKey);
    if (!cssCursor) {
      const source = document.createElement("canvas");
      source.width = shape.width;
      source.height = shape.height;
      source.getContext("2d")?.putImageData(shape, 0, 0);
      const rendered = document.createElement("canvas");
      rendered.width = renderedWidth;
      rendered.height = renderedHeight;
      rendered
        .getContext("2d")
        ?.drawImage(source, 0, 0, renderedWidth, renderedHeight);
      cssCursor = `url("${rendered.toDataURL()}") ${x} ${y}, default`;
      if (this.cursorDataUrlCache.size >= 16) {
        const oldest = this.cursorDataUrlCache.keys().next().value;
        if (oldest !== undefined) this.cursorDataUrlCache.delete(oldest);
      }
      this.cursorDataUrlCache.set(cacheKey, cssCursor);
    }
    this.canvas.style.setProperty("--desktop-cursor", cssCursor);
  }

  clear(): void {
    this.cursorDataUrlCache.clear();
    this.canvas.style.removeProperty("--desktop-cursor");
    this.cursorContext.clearRect(0, 0, this.overlay.width, this.overlay.height);
    this.drawnCursor = null;
  }
}
