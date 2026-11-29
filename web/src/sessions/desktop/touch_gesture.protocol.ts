export type TouchInteractionMode = "trackpad" | "direct";

export interface Point2D {
  x: number;
  y: number;
}

export interface RectLike {
  left: number;
  top: number;
  width: number;
  height: number;
}

export interface DesktopViewportTransform {
  scale: number;
  panX: number;
  panY: number;
}

export const kMinViewportScale = 1;
export const kMaxViewportScale = 4;

export function applyTrackpadAcceleration(
  dx: number,
  dy: number,
  dtMs: number,
): Point2D {
  const distance = Math.hypot(dx, dy);
  if (!distance) return { x: 0, y: 0 };
  const clampedDt = Math.max(4, Math.min(64, dtMs));
  const speed = distance / clampedDt;
  const gain =
    speed <= 0.15
      ? 0.85
      : Math.min(2.6, 0.85 + Math.max(0, speed - 0.15) * 1.45);
  return { x: dx * gain, y: dy * gain };
}

export function clientToRemotePoint(
  clientX: number,
  clientY: number,
  rect: RectLike,
  sourceWidth: number,
  sourceHeight: number,
): Point2D {
  if (
    rect.width <= 0 ||
    rect.height <= 0 ||
    sourceWidth <= 0 ||
    sourceHeight <= 0
  ) {
    return { x: 0, y: 0 };
  }
  return {
    x: Math.max(
      0,
      Math.min(
        sourceWidth - 1,
        Math.floor(((clientX - rect.left) * sourceWidth) / rect.width),
      ),
    ),
    y: Math.max(
      0,
      Math.min(
        sourceHeight - 1,
        Math.floor(((clientY - rect.top) * sourceHeight) / rect.height),
      ),
    ),
  };
}

export function clampViewportTransform(
  transform: DesktopViewportTransform,
  viewportWidth: number,
  viewportHeight: number,
  baseWidth: number,
  baseHeight: number,
): DesktopViewportTransform {
  const rawScale = Number.isFinite(transform.scale) ? transform.scale : 1;
  const scale = Math.min(
    kMaxViewportScale,
    Math.max(kMinViewportScale, rawScale),
  );
  if (
    scale <= 1.001 ||
    viewportWidth <= 0 ||
    viewportHeight <= 0 ||
    baseWidth <= 0 ||
    baseHeight <= 0
  ) {
    return { scale: 1, panX: 0, panY: 0 };
  }
  const baseLeft = Math.max(0, (viewportWidth - baseWidth) / 2);
  const baseTop = Math.max(0, (viewportHeight - baseHeight) / 2);
  const scaledW = baseWidth * scale;
  const scaledH = baseHeight * scale;
  const minPanX =
    scaledW <= viewportWidth
      ? (viewportWidth - scaledW) / 2 - baseLeft
      : viewportWidth - scaledW - baseLeft;
  const maxPanX = scaledW <= viewportWidth ? minPanX : -baseLeft;
  const minPanY =
    scaledH <= viewportHeight
      ? (viewportHeight - scaledH) / 2 - baseTop
      : viewportHeight - scaledH - baseTop;
  const maxPanY = scaledH <= viewportHeight ? minPanY : -baseTop;
  const panX = Math.min(
    maxPanX,
    Math.max(minPanX, Number.isFinite(transform.panX) ? transform.panX : 0),
  );
  const panY = Math.min(
    maxPanY,
    Math.max(minPanY, Number.isFinite(transform.panY) ? transform.panY : 0),
  );
  return { scale, panX, panY };
}

export function computePinchTransform(
  startTransform: DesktopViewportTransform,
  startMidpoint: Point2D,
  currentMidpoint: Point2D,
  scaleRatio: number,
  viewportRect: RectLike,
  baseWidth: number,
  baseHeight: number,
): DesktopViewportTransform {
  if (
    viewportRect.width <= 0 ||
    viewportRect.height <= 0 ||
    baseWidth <= 0 ||
    baseHeight <= 0
  ) {
    return { scale: 1, panX: 0, panY: 0 };
  }
  const safeRatio =
    Number.isFinite(scaleRatio) && scaleRatio > 0 ? scaleRatio : 1;
  const nextScale = Math.min(
    kMaxViewportScale,
    Math.max(kMinViewportScale, startTransform.scale * safeRatio),
  );
  const baseLeft = Math.max(0, (viewportRect.width - baseWidth) / 2);
  const baseTop = Math.max(0, (viewportRect.height - baseHeight) / 2);
  const startLocalX = startMidpoint.x - viewportRect.left;
  const startLocalY = startMidpoint.y - viewportRect.top;
  const currLocalX = currentMidpoint.x - viewportRect.left;
  const currLocalY = currentMidpoint.y - viewportRect.top;
  const contentX =
    (startLocalX - baseLeft - startTransform.panX) / startTransform.scale;
  const contentY =
    (startLocalY - baseTop - startTransform.panY) / startTransform.scale;
  const panX = currLocalX - baseLeft - contentX * nextScale;
  const panY = currLocalY - baseTop - contentY * nextScale;
  return clampViewportTransform(
    { scale: nextScale, panX, panY },
    viewportRect.width,
    viewportRect.height,
    baseWidth,
    baseHeight,
  );
}

export function classifyTwoFingerMotion(
  startP1: Point2D,
  startP2: Point2D,
  currP1: Point2D,
  currP2: Point2D,
  alreadyZoomed: boolean,
  canvasLocked: boolean,
): "pinch" | "scroll" | "undecided" {
  const startDist = Math.hypot(startP2.x - startP1.x, startP2.y - startP1.y);
  const currDist = Math.hypot(currP2.x - currP1.x, currP2.y - currP1.y);
  const distDelta = Math.abs(currDist - startDist);
  const midStartX = (startP1.x + startP2.x) / 2;
  const midStartY = (startP1.y + startP2.y) / 2;
  const midCurrX = (currP1.x + currP2.x) / 2;
  const midCurrY = (currP1.y + currP2.y) / 2;
  const midMove = Math.hypot(midCurrX - midStartX, midCurrY - midStartY);
  if (canvasLocked) {
    return midMove >= 6 ? "scroll" : "undecided";
  }
  if (distDelta >= 12) return "pinch";
  if (alreadyZoomed && (distDelta >= 8 || midMove >= 8)) return "pinch";
  if (midMove >= 8) return "scroll";
  return "undecided";
}
