import {
  clampViewportTransform,
  type DesktopViewportTransform,
} from "./touch_gesture.protocol";

export class DesktopViewport {
  private viewportResize: ResizeObserver | undefined;
  private scaleMode: "native" | "fit" = "fit";
  private resizeSequence = 0;
  private resizePending = false;
  private queuedResize: { width: number; height: number } | null = null;
  private resizeDeadline: ReturnType<typeof setTimeout> | undefined;
  private baseStageSize = { width: 0, height: 0 };
  private transform: DesktopViewportTransform = { scale: 1, panX: 0, panY: 0 };
  private onTransformChange: (transform: DesktopViewportTransform) => void =
    () => {};

  constructor(
    private readonly canvas: HTMLCanvasElement,
    private readonly source: { width: number; height: number },
    private readonly onLayoutChange: () => void,
    private readonly onStatus: (message: string) => void,
    private readonly onTransformScaleChange: (scale: number) => void = () => {},
  ) {}

  observe(signal: AbortSignal): void {
    this.viewportResize = new ResizeObserver(() => {
      this.sizeDesktop();
      this.onLayoutChange();
    });
    this.viewportResize.observe(this.canvas);
    this.observePixelRatio(signal);
    const viewport = this.canvas.closest("[data-desktop-viewport]");
    if (viewport) this.viewportResize.observe(viewport);
  }

  sizeDesktop(): void {
    const stage = this.canvas.parentElement;
    if (!stage) return;
    // CSS pixels already include OS scaling and browser zoom. Cancel that
    // scale so each decoded pixel occupies one physical display pixel.
    const ratio = window.devicePixelRatio || 1;
    const viewport = stage.parentElement;
    let width = this.source.width / ratio;
    let height = this.source.height / ratio;
    if (this.scaleMode === "fit" && viewport && width && height) {
      if (!viewport.clientWidth || !viewport.clientHeight) return;
      const scale = Math.min(
        viewport.clientWidth / width,
        viewport.clientHeight / height,
      );
      width *= scale;
      height *= scale;
      // Snap sub-2px rounding seams (from even-pixel video dimensions) flush to
      // the viewport so auto-fit mode leaves zero black border lines.
      if (
        Math.abs(width - viewport.clientWidth) <= 2 &&
        Math.abs(height - viewport.clientHeight) <= 2
      ) {
        width = viewport.clientWidth;
        height = viewport.clientHeight;
      }
    }
    stage.style.width = `${width}px`;
    stage.style.height = `${height}px`;
    this.baseStageSize = { width, height };
    this.applyTransform(this.transform);
  }

  setTransformListener(
    listener: (transform: DesktopViewportTransform) => void,
  ): void {
    this.onTransformChange = listener;
    listener(this.transform);
  }

  getTransform(): DesktopViewportTransform {
    return this.transform;
  }

  resetTransform(): void {
    this.applyTransform({ scale: 1, panX: 0, panY: 0 });
  }

  getMetrics(): {
    viewportRect: DOMRect;
    baseWidth: number;
    baseHeight: number;
  } | null {
    const stage = this.canvas.parentElement;
    const viewport = stage?.parentElement;
    if (
      !viewport ||
      this.baseStageSize.width <= 0 ||
      this.baseStageSize.height <= 0
    ) {
      return null;
    }
    return {
      viewportRect: viewport.getBoundingClientRect(),
      baseWidth: this.baseStageSize.width,
      baseHeight: this.baseStageSize.height,
    };
  }

  applyTransform(next: DesktopViewportTransform): void {
    const stage = this.canvas.parentElement;
    const viewport = stage?.parentElement;
    const clamped =
      stage &&
      viewport &&
      viewport.clientWidth > 0 &&
      viewport.clientHeight > 0 &&
      this.baseStageSize.width > 0 &&
      this.baseStageSize.height > 0
        ? clampViewportTransform(
            next,
            viewport.clientWidth,
            viewport.clientHeight,
            this.baseStageSize.width,
            this.baseStageSize.height,
          )
        : { scale: 1, panX: 0, panY: 0 };
    const changed =
      clamped.scale !== this.transform.scale ||
      clamped.panX !== this.transform.panX ||
      clamped.panY !== this.transform.panY;
    this.transform = clamped;
    if (stage) {
      const transformed =
        clamped.scale > 1.001 || clamped.panX !== 0 || clamped.panY !== 0;
      if (transformed) {
        stage.style.transformOrigin = "0 0";
        stage.style.transform = `translate3d(${clamped.panX.toFixed(2)}px, ${clamped.panY.toFixed(2)}px, 0) scale(${clamped.scale.toFixed(4)})`;
      } else if (stage.style.transform) {
        stage.style.transform = "";
        stage.style.transformOrigin = "";
      }
    }
    this.onTransformScaleChange(clamped.scale);
    if (changed) this.onTransformChange(clamped);
  }

  setScaleMode(mode: "native" | "fit"): void {
    this.scaleMode = mode;
    this.sizeDesktop();
    this.onLayoutChange();
  }

  applySourceDimensions(
    width: number,
    height: number,
    hasDisplayedFrame: boolean,
  ): void {
    this.source.width = width;
    this.source.height = height;
    if (!hasDisplayedFrame) {
      this.canvas.width = width;
      this.canvas.height = height;
    }
    this.canvas.dataset.sourceWidth = String(width);
    this.canvas.dataset.sourceHeight = String(height);
    this.sizeDesktop();
    this.onLayoutChange();
  }

  requestResize(
    width: number,
    height: number,
    canSend: () => boolean,
    send: (requestId: number, width: number, height: number) => void,
  ): void {
    if (
      !Number.isInteger(width) ||
      !Number.isInteger(height) ||
      width < 16 ||
      height < 16 ||
      width > 4096 ||
      height > 2160 ||
      width % 2 ||
      height % 2
    )
      return;
    if (!canSend() || this.resizePending) {
      this.queuedResize = { width, height };
      return;
    }
    this.queuedResize = null;
    this.resizePending = true;
    const requestId = ++this.resizeSequence;
    this.onStatus("正在调整远程分辨率…");
    this.resizeDeadline = setTimeout(() => {
      this.resizePending = false;
      const next = this.queuedResize;
      this.queuedResize = null;
      if (next) {
        this.requestResize(next.width, next.height, canSend, send);
        return;
      }
      this.onStatus("分辨率调整尚未确认，请检查当前画面");
    }, 15000);
    send(requestId, width, height);
  }

  flushQueued(
    canSend: () => boolean,
    send: (requestId: number, width: number, height: number) => void,
  ): void {
    if (!this.queuedResize || this.resizePending) return;
    const next = this.queuedResize;
    this.queuedResize = null;
    this.requestResize(next.width, next.height, canSend, send);
  }

  handleResizeResult(
    requestId: number,
    applied: boolean,
    canSend: () => boolean,
    send: (requestId: number, width: number, height: number) => void,
  ): boolean {
    if (requestId > this.resizeSequence) return false;
    if (requestId === this.resizeSequence) {
      clearTimeout(this.resizeDeadline);
      this.resizeDeadline = undefined;
      this.resizePending = false;
      const next = this.queuedResize;
      this.queuedResize = null;
      if (next) {
        this.requestResize(next.width, next.height, canSend, send);
        return true;
      }
      this.onStatus(
        applied
          ? "分辨率已应用，正在更新画面…"
          : "Windows 未能应用此分辨率，原会话保持连接",
      );
    }
    return true;
  }

  dispose(): void {
    this.viewportResize?.disconnect();
    this.viewportResize = undefined;
    clearTimeout(this.resizeDeadline);
    this.resizeDeadline = undefined;
    this.queuedResize = null;
    this.resizePending = false;
  }

  private observePixelRatio(signal: AbortSignal): void {
    const query = window.matchMedia(
      `(resolution: ${window.devicePixelRatio}dppx)`,
    );
    query.addEventListener(
      "change",
      () => {
        this.sizeDesktop();
        this.onLayoutChange();
        this.observePixelRatio(signal);
      },
      { once: true, signal },
    );
  }
}
