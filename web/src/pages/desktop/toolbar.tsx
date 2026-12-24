import { memo, useSyncExternalStore } from "react";
import { Button, Dropdown, Label } from "@heroui/react";
import { Choice } from "../../components/form";
import { Icon } from "../../components/icon";
import {
  SessionFilesButton,
  SessionRestartControl,
} from "../../components/session_actions";
import type { DesktopAudioState } from "../../sessions/desktop/audio.session";
import type { DesktopPerformance } from "../../sessions/desktop/desktop.types";
import { desktopShortcuts } from "../../sessions/desktop/shortcuts.protocol";
import type { DevicePlatform } from "../../modules/devices/device.types";
import { SessionFilesPanel } from "./files.panel";

export interface DesktopTelemetrySnapshot {
  sample: DesktopPerformance | null;
  bitrate: number;
}

export class DesktopTelemetryStore {
  private snapshot: DesktopTelemetrySnapshot = { sample: null, bitrate: 0 };
  private readonly listeners = new Set<() => void>();

  readonly subscribe = (listener: () => void): (() => void) => {
    this.listeners.add(listener);
    return () => {
      this.listeners.delete(listener);
    };
  };

  readonly getSnapshot = (): DesktopTelemetrySnapshot => this.snapshot;

  setSample(sample: DesktopPerformance | null): void {
    if (this.snapshot.sample === sample) return;
    this.snapshot = { ...this.snapshot, sample };
    this.emit();
  }

  setBitrate(bitrate: number): void {
    if (this.snapshot.bitrate === bitrate) return;
    this.snapshot = { ...this.snapshot, bitrate };
    this.emit();
  }

  reset(): void {
    if (this.snapshot.sample === null && this.snapshot.bitrate === 0) return;
    this.snapshot = { sample: null, bitrate: 0 };
    this.emit();
  }

  private emit(): void {
    for (const listener of this.listeners) {
      listener();
    }
  }
}

export const DesktopStatsBadge = memo(function DesktopStatsBadge({
  telemetry,
}: {
  telemetry: DesktopTelemetryStore;
}) {
  const { sample, bitrate } = useSyncExternalStore(
    telemetry.subscribe,
    telemetry.getSnapshot,
  );
  return (
    <div className="text-muted flex shrink-0 flex-wrap items-center gap-2 p-0 text-xs max-md:gap-1">
      <span>
        {`${(sample?.framesPerSecond ?? 0).toFixed(0)} FPS · ${(bitrate / 1000000).toFixed(1)} Mbps`}
      </span>
    </div>
  );
});

export interface DesktopToolbarProps {
  deviceId: string;
  deviceName: string;
  platform: DevicePlatform;
  sessionId: string;
  writeControl: boolean;
  fullscreen: boolean;
  ended: boolean;
  modes: { width: number; height: number }[];
  customResolutionSupported: boolean;
  autoResolution: boolean;
  displaySize: { width: number; height: number } | null;
  scale: "fit" | "native";
  audioState: DesktopAudioState;
  canRestart: boolean;
  telemetry: DesktopTelemetryStore;
  onShortcut: (id: string) => void;
  onSelectResolution: (value: string) => void;
  onSelectScale: (mode: "fit" | "native") => void;
  onToggleAudio: () => void;
  onToggleFullscreen: () => void;
  onClose: () => void;
}

export const DesktopToolbar = memo(function DesktopToolbar({
  deviceId,
  deviceName,
  platform,
  sessionId,
  writeControl,
  fullscreen,
  ended,
  modes,
  customResolutionSupported,
  autoResolution,
  displaySize,
  scale,
  audioState,
  canRestart,
  telemetry,
  onShortcut,
  onSelectResolution,
  onSelectScale,
  onToggleAudio,
  onToggleFullscreen,
  onClose,
}: DesktopToolbarProps) {
  return (
    <div
      className="flex shrink-0 flex-wrap items-center gap-1.5 px-3 py-1.5 max-md:px-2"
      hidden={fullscreen}
    >
      {writeControl && (
        <>
          <Dropdown>
            <Button variant="tertiary" isDisabled={ended}>
              快捷键
            </Button>
            <Dropdown.Popover placement="bottom start" className="desktop-menu">
              <Dropdown.Menu
                onAction={(key) => {
                  const shortcut = desktopShortcuts.find(
                    (item) => item.id === key,
                  );
                  if (shortcut) onShortcut(shortcut.id);
                }}
              >
                {desktopShortcuts.map((item) => (
                  <Dropdown.Item
                    id={item.id}
                    key={item.id}
                    textValue={item.label}
                  >
                    <Label>{item.label}</Label>
                  </Dropdown.Item>
                ))}
              </Dropdown.Menu>
            </Dropdown.Popover>
          </Dropdown>
          {modes.length > 0 && (
            <Choice
              compact
              label="Windows 分辨率"
              disabled={ended}
              value={
                customResolutionSupported && autoResolution
                  ? "auto"
                  : displaySize
                    ? `${displaySize.width}x${displaySize.height}`
                    : ""
              }
              onChange={onSelectResolution}
              items={[
                ...(customResolutionSupported
                  ? [
                      {
                        id: "auto",
                        label: displaySize
                          ? `跟随窗口 (${displaySize.width} × ${displaySize.height})`
                          : "跟随窗口",
                      },
                    ]
                  : []),
                ...modes.map((item) => ({
                  id: `${item.width}x${item.height}`,
                  label: `${item.width} × ${item.height}`,
                })),
              ]}
            />
          )}
        </>
      )}
      {(!customResolutionSupported ||
        !autoResolution ||
        !writeControl ||
        !modes.length) && (
        <Choice
          compact
          label="显示比例"
          value={scale}
          onChange={(value) =>
            onSelectScale(value === "native" ? "native" : "fit")
          }
          items={[
            { id: "fit", label: "适应大小" },
            { id: "native", label: "原始大小" },
          ]}
        />
      )}
      <DesktopStatsBadge telemetry={telemetry} />
      <div className="flex-1" />
      {audioState !== "unsupported" && (
        <Button
          variant="tertiary"
          isDisabled={ended || audioState === "unavailable"}
          onPress={onToggleAudio}
        >
          <Icon
            name={audioState === "playing" ? "volume" : "volume-off"}
            className="size-4"
          />
          <span>
            {audioState === "blocked"
              ? "点击开启声音"
              : audioState === "unavailable"
                ? "无音频设备"
                : audioState === "muted"
                  ? "已静音"
                  : "声音"}
          </span>
        </Button>
      )}
      <SessionFilesButton disabled={ended} resetKey={sessionId}>
        <SessionFilesPanel
          deviceId={deviceId}
          sessionId={sessionId}
          writeControl={writeControl}
          platform={platform}
        />
      </SessionFilesButton>
      <Button variant="tertiary" onPress={onToggleFullscreen}>
        全屏
      </Button>
      <SessionRestartControl
        deviceId={deviceId}
        deviceName={deviceName}
        platform={platform}
        canRestart={canRestart}
        disabled={ended}
        resetKey={sessionId}
      />
      <Button variant="tertiary" onPress={onClose}>
        关闭
      </Button>
    </div>
  );
});
