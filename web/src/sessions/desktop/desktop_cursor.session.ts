import type { ultraterimal } from "../../generated/session";

function fnv1a(bytes: Uint8Array): number {
  let hash = 0x811c9dc5;
  for (let i = 0; i < bytes.length; i++) {
    hash ^= bytes[i]!;
    hash = Math.imul(hash, 0x01000193);
  }
  return hash >>> 0;
}

const fallbackCursorSvg =
  "data:image/svg+xml;utf8," +
  encodeURIComponent(
    '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24"><path d="M4 2L4 19L8.5 14.5L11.5 21L14 19.8L11 13.5L17.5 13.5Z" fill="#111317" stroke="#ffffff" stroke-width="1.6" stroke-linejoin="round"/></svg>',
  );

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
  private touchCursorVisible = false;
  private touchCursorPosition: { x: number; y: number } | null = null;
  private touchOverlay: HTMLDivElement | null = null;
  private touchCursorImage: HTMLImageElement | null = null;
  private currentCursorDataUrl = "";
  private currentRenderedSize = {
    width: 20,
    height: 20,
    hotspotX: 0,
    hotspotY: 0,
  };
  private viewportScale = 1;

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

    if (!this.touchCursorPosition && this.source.width && this.source.height) {
      this.touchCursorPosition = {
        x: Math.max(0, Math.min(this.source.width - 1, cursor.x)),
        y: Math.max(0, Math.min(this.source.height - 1, cursor.y)),
      };
    }

    if (visibleChanged || shapeChanged) {
      this.updateLocal(stopped);
    }
  }

  getTouchCursorPosition(): { x: number; y: number } {
    if (this.touchCursorPosition) {
      return {
        x: Math.max(
          0,
          Math.min(
            Math.max(0, this.source.width - 1),
            this.touchCursorPosition.x,
          ),
        ),
        y: Math.max(
          0,
          Math.min(
            Math.max(0, this.source.height - 1),
            this.touchCursorPosition.y,
          ),
        ),
      };
    }
    return {
      x: Math.floor(this.source.width / 2),
      y: Math.floor(this.source.height / 2),
    };
  }

  setTouchCursorPosition(remoteX: number, remoteY: number): void {
    this.touchCursorPosition = {
      x: Math.max(0, Math.min(Math.max(0, this.source.width - 1), remoteX)),
      y: Math.max(0, Math.min(Math.max(0, this.source.height - 1), remoteY)),
    };
    this.renderTouchOverlay();
  }

  setTouchCursorVisible(visible: boolean): void {
    if (this.touchCursorVisible === visible) return;
    this.touchCursorVisible = visible;
    this.renderTouchOverlay();
  }

  setViewportScale(scale: number): void {
    const safeScale = Number.isFinite(scale) && scale > 0 ? scale : 1;
    if (this.viewportScale === safeScale) return;
    this.viewportScale = safeScale;
    this.renderTouchOverlay();
  }

  private ensureTouchOverlay(): HTMLDivElement | null {
    if (this.touchOverlay) return this.touchOverlay;
    const stage = this.canvas.parentElement;
    if (!stage || typeof document === "undefined") return null;
    const overlay = document.createElement("div");
    overlay.dataset.touchCursor = "true";
    overlay.style.position = "absolute";
    overlay.style.left = "0";
    overlay.style.top = "0";
    overlay.style.pointerEvents = "none";
    overlay.style.zIndex = "5";
    overlay.style.transformOrigin = "0 0";
    overlay.style.willChange = "transform";
    overlay.style.display = "none";
    const img = document.createElement("img");
    img.alt = "";
    img.draggable = false;
    img.style.display = "block";
    img.style.pointerEvents = "none";
    img.src = this.currentCursorDataUrl || fallbackCursorSvg;
    overlay.appendChild(img);
    stage.appendChild(overlay);
    this.touchOverlay = overlay;
    this.touchCursorImage = img;
    return overlay;
  }

  private renderTouchOverlay(): void {
    if (!this.writeControl || !this.touchCursorVisible) {
      if (this.touchOverlay) this.touchOverlay.style.display = "none";
      return;
    }
    if (!this.source.width || !this.source.height) return;
    const stage = this.canvas.parentElement;
    if (!stage) return;
    const overlay = this.ensureTouchOverlay();
    if (!overlay || !this.touchCursorImage) return;
    const stageWidth =
      parseFloat(stage.style.width) || this.canvas.clientWidth || 0;
    const stageHeight =
      parseFloat(stage.style.height) || this.canvas.clientHeight || 0;
    if (stageWidth <= 0 || stageHeight <= 0) {
      overlay.style.display = "none";
      return;
    }
    const pos = this.getTouchCursorPosition();
    const cssX = (pos.x / this.source.width) * stageWidth;
    const cssY = (pos.y / this.source.height) * stageHeight;
    const inverseScale = 1 / this.viewportScale;
    const hotspotX = this.currentRenderedSize.hotspotX * inverseScale;
    const hotspotY = this.currentRenderedSize.hotspotY * inverseScale;
    const src = this.currentCursorDataUrl || fallbackCursorSvg;
    if (this.touchCursorImage.src !== src) {
      this.touchCursorImage.src = src;
    }
    this.touchCursorImage.style.width = `${this.currentRenderedSize.width}px`;
    this.touchCursorImage.style.height = `${this.currentRenderedSize.height}px`;
    overlay.style.display = "block";
    overlay.style.transform = `translate3d(${(cssX - hotspotX).toFixed(2)}px, ${(cssY - hotspotY).toFixed(2)}px, 0) scale(${inverseScale.toFixed(4)})`;
  }

  updateLocal(stopped: boolean): void {
    if (!this.writeControl || stopped) return;
    if (!this.visible) {
      if (this.lastAppliedCursor !== "none") {
        this.lastAppliedCursor = "none";
        this.canvas.style.setProperty("--desktop-cursor", "none");
      }
      this.currentCursorDataUrl = "";
      this.currentRenderedSize = {
        width: 20,
        height: 20,
        hotspotX: 2,
        hotspotY: 2,
      };
      this.renderTouchOverlay();
      return;
    }
    const shape = this.cursorShape;
    if (!shape || !this.source.width || !this.source.height) {
      this.renderTouchOverlay();
      return;
    }
    const bounds = this.canvas.getBoundingClientRect();
    let scaleX = bounds.width / this.source.width / this.viewportScale;
    let scaleY = bounds.height / this.source.height / this.viewportScale;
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
    this.currentCursorDataUrl = dataUrl;
    this.currentRenderedSize = {
      width: renderedWidth,
      height: renderedHeight,
      hotspotX: x,
      hotspotY: y,
    };
    const cssCursor = `url("${dataUrl}") ${x} ${y}, default`;
    if (cssCursor !== this.lastAppliedCursor) {
      this.lastAppliedCursor = cssCursor;
      this.canvas.style.setProperty("--desktop-cursor", cssCursor);
    }
    this.renderTouchOverlay();
  }

  clear(): void {
    this.cursorDataUrlCache.clear();
    this.lastAppliedCursor = "";
    this.canvas.style.removeProperty("--desktop-cursor");
    this.touchCursorVisible = false;
    this.touchCursorPosition = null;
    this.currentCursorDataUrl = "";
    this.touchOverlay?.remove();
    this.touchOverlay = null;
    this.touchCursorImage = null;
    this.sourceCanvas = null;
    this.sourceContext = null;
    this.scaledCanvas = null;
    this.scaledContext = null;
  }
}
