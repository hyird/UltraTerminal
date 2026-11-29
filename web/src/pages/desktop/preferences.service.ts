import type { TouchInteractionMode } from "../../sessions/desktop/touch_gesture.protocol";

export interface DesktopPreferences {
  scale: "fit" | "native";
  resolution: { width: number; height: number } | "auto" | null;
  muted: boolean;
}

function storageKey(userId: string, deviceId: string) {
  return `ultraterimal.desktop.v1:${encodeURIComponent(userId)}:${encodeURIComponent(deviceId)}`;
}

function touchStorageKey(userId: string, deviceId: string) {
  return `ultraterimal.desktop.touch.v1:${encodeURIComponent(userId)}:${encodeURIComponent(deviceId)}`;
}

export function loadDesktopTouchMode(
  userId: string,
  deviceId: string,
): TouchInteractionMode {
  try {
    const raw = localStorage.getItem(touchStorageKey(userId, deviceId));
    return raw === "direct" ? "direct" : "trackpad";
  } catch {
    return "trackpad";
  }
}

export function saveDesktopTouchMode(
  userId: string,
  deviceId: string,
  mode: TouchInteractionMode,
): void {
  try {
    localStorage.setItem(touchStorageKey(userId, deviceId), mode);
  } catch {
    // Ignore storage failures.
  }
}

export function loadDesktopPreferences(
  userId: string,
  deviceId: string,
): DesktopPreferences {
  const defaults: DesktopPreferences = {
    scale: "fit",
    resolution: "auto",
    muted: false,
  };
  try {
    const value: unknown = JSON.parse(
      localStorage.getItem(storageKey(userId, deviceId)) ?? "null",
    );
    if (!value || typeof value !== "object") return defaults;
    if ("scale" in value && value.scale === "native") defaults.scale = "native";
    if ("muted" in value && typeof value.muted === "boolean") {
      defaults.muted = value.muted;
    }
    if ("resolution" in value && value.resolution === "auto") {
      defaults.resolution = "auto";
    } else if (
      "resolution" in value &&
      value.resolution &&
      typeof value.resolution === "object"
    ) {
      const mode = value.resolution;
      if (
        "width" in mode &&
        "height" in mode &&
        typeof mode.width === "number" &&
        typeof mode.height === "number" &&
        Number.isInteger(mode.width) &&
        Number.isInteger(mode.height) &&
        mode.width >= 16 &&
        mode.width <= 4096 &&
        mode.height >= 16 &&
        mode.height <= 2160 &&
        mode.width % 2 === 0 &&
        mode.height % 2 === 0
      )
        defaults.resolution = { width: mode.width, height: mode.height };
    }
  } catch {
    // Invalid or unavailable browser storage must not prevent a connection.
  }
  saveDesktopPreferences(userId, deviceId, defaults);
  return defaults;
}

export function saveDesktopPreferences(
  userId: string,
  deviceId: string,
  value: DesktopPreferences,
): void {
  try {
    localStorage.setItem(
      storageKey(userId, deviceId),
      JSON.stringify({
        scale: value.scale,
        resolution: value.resolution,
        muted: value.muted,
      }),
    );
  } catch {
    // Keep the current session usable when browser storage is unavailable.
  }
}
