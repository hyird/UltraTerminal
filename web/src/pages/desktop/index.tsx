import { memo, useEffect, useRef, useState } from "react";
import {
  Button,
  Dropdown,
  Label,
  Popover,
  ToggleButton,
  ToggleButtonGroup,
} from "@heroui/react";
import { useLocation } from "react-router";
import {
  Choice,
  Dialog,
  Field,
  FormActions,
  Notice,
  failureText,
} from "../../components/form";
import { Icon } from "../../components/icon";
import {
  SessionFilesButton,
  SessionRestartControl,
} from "../../components/session_actions";
import { useDesktops, type SessionEntry } from "../../store/desktops";
import { useAuth } from "../../store/auth";
import {
  loadDesktopPreferences,
  loadDesktopTouchMode,
  saveDesktopPreferences,
  saveDesktopTouchMode,
  type DesktopPreferences,
} from "./preferences.service";
import { DesktopSession } from "../../sessions/desktop/desktop.session";
import type { DesktopAudioState } from "../../sessions/desktop/audio.session";
import { desktopShortcuts } from "../../sessions/desktop/shortcuts.protocol";
import type { DesktopPerformance } from "../../sessions/desktop/desktop.types";
import type { VirtualModifierSnapshot } from "../../sessions/desktop/input.session";
import type { TouchInteractionMode } from "../../sessions/desktop/touch_gesture.protocol";
import { closeDesktop, restartPermission } from "../devices/device.service";
import { DesktopReconnect } from "./reconnect.service";
import { DesktopFilesPanel } from "./files.panel";
import {
  DesktopSoftKeyboardBar,
  ImmersiveFloatingCapsule,
} from "./mobile_controls";
import { requestApproval } from "../identity/identity.service";
import { useApprovals } from "../../store/devices";
import { TerminalPanel } from "../terminal";

type DesktopOnlyEntry = Extract<SessionEntry, { kind: "desktop" }>;

export function DesktopWorkspace() {
  const { pathname } = useLocation();
  const { entries, active, close } = useDesktops();
  const visible = pathname === "/workbench/sessions";
  return (
    <section
      hidden={!visible}
      className="relative flex h-[calc(100dvh-var(--workspace-navbar-height))] min-h-0 min-w-0 max-w-full flex-col overflow-hidden"
      aria-label="远程会话工作区"
    >
      {entries.map((entry) =>
        entry.kind === "terminal" ? (
          <TerminalPanel
            key={entry.tabKey}
            entry={entry}
            visible={visible && active === entry.ticket.id}
            onClose={() => close(entry.ticket.id)}
          />
        ) : (
          <DesktopPanel
            key={entry.tabKey}
            entry={entry}
            visible={visible && active === entry.ticket.id}
            onClose={() => close(entry.ticket.id)}
          />
        ),
      )}
    </section>
  );
}
export function DesktopTabs() {
  const { entries, active, activate } = useDesktops();
  return (
    <ToggleButtonGroup
      aria-label="远程会话"
      selectionMode="single"
      disallowEmptySelection
      selectedKeys={active ? [active] : []}
      onSelectionChange={(keys) => {
        const key = keys.values().next().value;
        if (typeof key === "string") activate(key);
      }}
    >
      {entries.map((entry) => (
        <ToggleButton
          key={entry.ticket.id}
          id={entry.ticket.id}
          aria-label={
            entry.kind === "terminal"
              ? `${entry.device.name} 终端`
              : entry.device.name
          }
        >
          <span className="inline-flex items-center gap-1.5">
            <Icon
              name={entry.kind === "terminal" ? "terminal" : "display"}
              className="size-3.5"
            />
            <span>{entry.device.name}</span>
          </span>
        </ToggleButton>
      ))}
    </ToggleButtonGroup>
  );
}
function DesktopPanel({
  entry,
  visible,
  onClose,
}: {
  entry: DesktopOnlyEntry;
  visible: boolean;
  onClose: () => void;
}) {
  const canvas = useRef<HTMLCanvasElement>(null);
  const session = useRef<DesktopSession | null>(null);
  const root = useRef<HTMLDivElement>(null);
  const [fullscreen, setFullscreen] = useState(false);
  const [immersive, setImmersive] = useState(false);
  const [isCoarsePointer, setIsCoarsePointer] = useState(() =>
    typeof window !== "undefined"
      ? (window.matchMedia?.("(pointer: coarse)").matches ?? false)
      : false,
  );
  const [isCompactViewport, setIsCompactViewport] = useState(() =>
    typeof window !== "undefined"
      ? (window.matchMedia?.("(max-width: 767px)").matches ?? false)
      : false,
  );
  const latestCoarsePointer = useRef(isCoarsePointer);
  latestCoarsePointer.current = isCoarsePointer;
  const [status, setStatus] = useState("正在建立加密连接…");
  const [ended, setEnded] = useState(false);
  const userId = useAuth().user?.id ?? "";
  const [touchMode, setTouchMode] = useState<TouchInteractionMode>(() =>
    loadDesktopTouchMode(userId, entry.device.id),
  );
  const latestTouchMode = useRef(touchMode);
  latestTouchMode.current = touchMode;
  const [canvasLocked, setCanvasLocked] = useState(false);
  const latestCanvasLocked = useRef(canvasLocked);
  latestCanvasLocked.current = canvasLocked;
  const [viewportScale, setViewportScale] = useState(1);
  const [keyboardOpen, setKeyboardOpen] = useState(false);
  const latestKeyboardOpen = useRef(keyboardOpen);
  latestKeyboardOpen.current = keyboardOpen;
  const [stickyModifiers, setStickyModifiers] =
    useState<VirtualModifierSnapshot>({});
  const [dragHold, setDragHold] = useState<{
    active: boolean;
    x: number;
    y: number;
  }>({ active: false, x: 0, y: 0 });
  const [preferences, setPreferences] = useState(() => {
    const loaded = loadDesktopPreferences(userId, entry.device.id);
    if (
      entry.ticket.writeControl &&
      (loaded.resolution === "auto" || loaded.resolution === null) &&
      loaded.scale !== "fit"
    ) {
      return { ...loaded, scale: "fit" as const };
    }
    return loaded;
  });
  const { scale } = preferences;
  const initialPreferences = useRef(preferences);
  const latestMuted = useRef(preferences.muted);
  latestMuted.current = preferences.muted;
  const latestScale = useRef(preferences.scale);
  latestScale.current = preferences.scale;
  const latestPreferences = useRef(preferences);
  latestPreferences.current = preferences;
  const resolutionRestored = useRef(false);
  const [audioState, setAudioState] =
    useState<DesktopAudioState>("unsupported");
  function updatePreferences(change: Partial<DesktopPreferences>) {
    setPreferences(() => {
      const next = { ...latestPreferences.current, ...change };
      latestPreferences.current = next;
      saveDesktopPreferences(userId, entry.device.id, next);
      return next;
    });
  }
  const [modes, setModes] = useState<{ width: number; height: number }[]>([]);
  const [customResolutionSupported, setCustomResolutionSupported] =
    useState(false);
  const [sample, setSample] = useState<DesktopPerformance | null>(null);
  const [bitrate, setBitrate] = useState(0);
  const [canRestart, setCanRestart] = useState(false);
  const [autoResolution, setAutoResolution] = useState(
    () =>
      !isCoarsePointer &&
      (initialPreferences.current.resolution === "auto" ||
        initialPreferences.current.resolution === null),
  );
  const [resizingTarget, setResizingTarget] = useState<{
    width: number;
    height: number;
  } | null>(null);
  const resizingTargetRef = useRef<{ width: number; height: number } | null>(
    null,
  );
  resizingTargetRef.current = resizingTarget;
  const resizingClearTimer = useRef<ReturnType<typeof setTimeout> | undefined>(
    undefined,
  );
  const lastAutoResize = useRef("");
  const viewport = useRef<HTMLDivElement>(null);
  function triggerResize(width: number, height: number) {
    const target = { width, height };
    resizingTargetRef.current = target;
    setResizingTarget(target);
    clearTimeout(resizingClearTimer.current);
    resizingClearTimer.current = setTimeout(() => {
      resizingTargetRef.current = null;
      setResizingTarget(null);
    }, 4000);
    session.current?.resize(width, height);
  }
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState("");
  const desktops = useDesktops();
  const desktopsRef = useRef(desktops);
  desktopsRef.current = desktops;
  const reconnect = useRef<DesktopReconnect | null>(null);
  const [verification, setVerification] = useState<"totp" | "telegram" | null>(
    null,
  );
  const [code, setCode] = useState("");
  const [approvalId, setApprovalId] = useState("");
  const [approvalExpiresAt, setApprovalExpiresAt] = useState(0);
  const approvals = useApprovals();
  const approval = approvals.find((item) => item.id === approvalId);
  useEffect(() => {
    const syncFullscreen = () =>
      setFullscreen(document.fullscreenElement === root.current);
    document.addEventListener("fullscreenchange", syncFullscreen);
    syncFullscreen();
    return () =>
      document.removeEventListener("fullscreenchange", syncFullscreen);
  }, []);
  useEffect(() => {
    if (typeof window === "undefined" || !window.matchMedia) return;
    const coarseQuery = window.matchMedia("(pointer: coarse)");
    const compactQuery = window.matchMedia("(max-width: 767px)");
    const updateMedia = () => {
      setIsCoarsePointer(coarseQuery.matches);
      setIsCompactViewport(compactQuery.matches);
    };
    updateMedia();
    coarseQuery.addEventListener("change", updateMedia);
    compactQuery.addEventListener("change", updateMedia);
    return () => {
      coarseQuery.removeEventListener("change", updateMedia);
      compactQuery.removeEventListener("change", updateMedia);
    };
  }, []);
  useEffect(() => {
    if (!visible && immersive) setImmersive(false);
  }, [visible, immersive]);
  useEffect(() => {
    if (!visible || !immersive) return;
    document.documentElement.dataset.sessionImmersive = "true";
    return () => {
      delete document.documentElement.dataset.sessionImmersive;
    };
  }, [visible, immersive]);
  useEffect(() => {
    if (!approvalId || !approvalExpiresAt) return;
    const timer = setTimeout(
      () => {
        setApprovalId("");
        setStatus("连接验证已过期，请重新申请");
      },
      Math.max(0, approvalExpiresAt * 1000 - Date.now()),
    );
    return () => clearTimeout(timer);
  }, [approvalId, approvalExpiresAt]);
  useEffect(() => {
    if (!approval) return;
    if (approval.state === "approved") {
      setVerification(null);
      setApprovalId("");
      void reconnect.current?.resume(undefined, approval.id);
    } else if (
      ["denied", "cancelled", "expired", "failed"].includes(approval.state)
    ) {
      setStatus("连接验证未通过或已过期，请重新申请");
      setApprovalId("");
    }
  }, [approval]);
  async function verifyReconnect(event: React.FormEvent) {
    event.preventDefault();
    if (busy) return;
    setBusy(true);
    setError("");
    try {
      if (verification === "totp") {
        setVerification(null);
        await reconnect.current?.resume(code);
        setCode("");
      } else {
        const result = await requestApproval(
          entry.device.id,
          entry.ticket.writeControl,
        );
        setApprovalId(result.id);
        setApprovalExpiresAt(result.expiresAt);
        setStatus("请在你绑定的 Telegram 中确认，通过后自动重连");
      }
    } catch (error) {
      setError(failureText(error));
    } finally {
      setBusy(false);
    }
  }
  const latestAutoResolution = useRef(autoResolution);
  latestAutoResolution.current = autoResolution;
  const latestVisible = useRef(visible);
  latestVisible.current = visible;
  const reconnectFailuresRef = useRef(entry.reconnectFailures ?? 0);
  reconnectFailuresRef.current = entry.reconnectFailures ?? 0;
  useEffect(() => {
    let live = true;
    const currentTicket = entry.ticket;
    const deviceId = entry.device.id;
    setEnded(false);
    setStatus("正在建立加密连接…");
    setVerification(null);
    setCode("");
    setApprovalId("");
    setApprovalExpiresAt(0);
    setError("");
    setBusy(false);
    clearTimeout(resizingClearTimer.current);
    resizingTargetRef.current = null;
    setResizingTarget(null);
    lastAutoResize.current = "";
    setCustomResolutionSupported(false);
    setAudioState("unsupported");
    resolutionRestored.current = false;
    if (!canvas.current) return;
    try {
      session.current = new DesktopSession(
        currentTicket,
        canvas.current,
        (message) => {
          if (live) setStatus(message);
        },
        (hadFrame, retryable) => {
          if (!live) return;
          setEnded(true);
          setBitrate(0);
          setSample(null);
          if (!retryable) return;
          reconnect.current = new DesktopReconnect(
            currentTicket.id,
            deviceId,
            currentTicket.writeControl,
            hadFrame ? 0 : reconnectFailuresRef.current,
            (ticket, failures) =>
              desktopsRef.current.replace(currentTicket.id, ticket, failures),
            (message) => {
              if (live) setStatus(message);
            },
            (method) => {
              if (live) setVerification(method);
            },
          );
          reconnect.current.start();
        },
        (nextModes, nextCustomResolution = false) => {
          if (!live) return;
          setModes(nextModes);
          setCustomResolutionSupported(nextCustomResolution);
          if (!nextCustomResolution) {
            setAutoResolution(false);
            session.current?.setScaleMode(latestScale.current);
          } else {
            const prefRes = latestPreferences.current.resolution;
            const shouldAuto =
              !latestCoarsePointer.current &&
              (prefRes === "auto" || prefRes === null);
            setAutoResolution(shouldAuto);
            if (shouldAuto) {
              session.current?.setScaleMode("fit");
            }
          }
        },
        setBitrate,
        setSample,
        latestMuted.current,
        (nextAudio) => {
          if (live) setAudioState(nextAudio);
        },
      );
      session.current.setTouchMode(latestTouchMode.current);
      session.current.setCanvasLocked(latestCanvasLocked.current);
      session.current.setFocusPreserver(() => latestKeyboardOpen.current);
      session.current.setViewportUiListener((transform) => {
        if (live) setViewportScale(transform.scale);
      });
      session.current.setStickyModifiersListener((modifiers) => {
        if (live) setStickyModifiers(modifiers);
      });
      session.current.setDragHoldListener(
        (active, clientX = 0, clientY = 0) => {
          if (live) setDragHold({ active, x: clientX, y: clientY });
        },
      );
      session.current.setScaleMode(
        latestAutoResolution.current && currentTicket.writeControl
          ? "fit"
          : latestScale.current,
      );
      session.current.setVisible(latestVisible.current);
    } catch (error) {
      setStatus(failureText(error));
      setEnded(true);
    }
    void restartPermission(deviceId)
      .then((allowed) => {
        if (live) setCanRestart(allowed);
      })
      .catch(() => {});
    return () => {
      live = false;
      clearTimeout(resizingClearTimer.current);
      resizingTargetRef.current = null;
      reconnect.current?.stop();
      reconnect.current = null;
      session.current?.stop();
      session.current = null;
      void closeDesktop(currentTicket.id).catch(() => {});
    };
  }, [entry.ticket, entry.device.id]);
  useEffect(() => {
    session.current?.setVisible(visible);
    if (!visible || ended || !entry.ticket.writeControl) return;
    const frame = requestAnimationFrame(() => {
      canvas.current?.focus();
    });
    return () => cancelAnimationFrame(frame);
  }, [visible, ended, entry.ticket.writeControl]);
  useEffect(() => {
    if (resolutionRestored.current || !sample?.width || !modes.length) return;
    resolutionRestored.current = true;
    const resolution = initialPreferences.current.resolution;
    if (
      resolution &&
      resolution !== "auto" &&
      modes.some(
        (mode) =>
          mode.width === resolution.width && mode.height === resolution.height,
      ) &&
      (sample.width !== resolution.width || sample.height !== resolution.height)
    ) {
      session.current?.resize(resolution.width, resolution.height);
    }
  }, [modes, sample?.width, sample?.height]);
  useEffect(() => {
    if (
      resizingTarget &&
      sample?.width === resizingTarget.width &&
      sample?.height === resizingTarget.height
    ) {
      clearTimeout(resizingClearTimer.current);
      setResizingTarget(null);
    }
  }, [resizingTarget, sample?.width, sample?.height]);
  useEffect(() => {
    return () => clearTimeout(resizingClearTimer.current);
  }, []);
  useEffect(() => {
    if (
      !customResolutionSupported ||
      !autoResolution ||
      !visible ||
      ended ||
      !entry.ticket.writeControl ||
      !sample?.width
    ) {
      return;
    }
    const container = viewport.current;
    if (!container) return;
    let timer: ReturnType<typeof setTimeout> | undefined;
    const schedule = () => {
      clearTimeout(timer);
      timer = setTimeout(() => {
        const rect = container.getBoundingClientRect();
        if (rect.width < 1 || rect.height < 1) return;
        const dpr = window.devicePixelRatio || 1;
        const width = Math.min(
          3840,
          Math.max(640, Math.round((rect.width * dpr) / 2) * 2),
        );
        const height = Math.min(
          2160,
          Math.max(480, Math.round((rect.height * dpr) / 2) * 2),
        );
        const targetKey = `${width}x${height}`;
        if (
          width >= 640 &&
          height >= 480 &&
          lastAutoResize.current !== targetKey &&
          (sample.width !== width || sample.height !== height) &&
          (resizingTargetRef.current?.width !== width ||
            resizingTargetRef.current?.height !== height)
        ) {
          lastAutoResize.current = targetKey;
          triggerResize(width, height);
        }
      }, 50);
    };
    schedule();
    const observer = new ResizeObserver(schedule);
    observer.observe(container);
    window.addEventListener("resize", schedule);
    return () => {
      clearTimeout(timer);
      observer.disconnect();
      window.removeEventListener("resize", schedule);
    };
  }, [
    customResolutionSupported,
    autoResolution,
    visible,
    ended,
    entry.ticket.writeControl,
    sample?.width,
    sample?.height,
  ]);
  const isFullscreen = fullscreen || immersive;
  const isMobileToolbar = isCoarsePointer || isCompactViewport;
  const zoomed = viewportScale > 1.01;

  function toggleTouchMode() {
    const next: TouchInteractionMode =
      touchMode === "trackpad" ? "direct" : "trackpad";
    setTouchMode(next);
    saveDesktopTouchMode(userId, entry.device.id, next);
    session.current?.setTouchMode(next);
  }

  function toggleCanvasLocked() {
    const next = !canvasLocked;
    setCanvasLocked(next);
    session.current?.setCanvasLocked(next);
  }

  function toggleFullscreen() {
    if (document.fullscreenElement === root.current) {
      void document.exitFullscreen().catch(() => {});
      return;
    }
    if (immersive) {
      setImmersive(false);
      return;
    }
    if (root.current?.requestFullscreen) {
      void root.current.requestFullscreen().catch(() => setImmersive(true));
      return;
    }
    setImmersive(true);
  }

  function renderResolutionChoice() {
    if (!entry.ticket.writeControl || !modes.length) return null;
    return (
      <Choice
        compact
        label="Windows 分辨率"
        disabled={ended}
        value={
          customResolutionSupported && autoResolution
            ? "auto"
            : sample
              ? `${sample.width}x${sample.height}`
              : ""
        }
        onChange={(value) => {
          if (value === "auto") {
            if (!customResolutionSupported) return;
            resolutionRestored.current = true;
            lastAutoResize.current = "";
            setAutoResolution(true);
            session.current?.setScaleMode("fit");
            updatePreferences({ scale: "fit", resolution: "auto" });
            return;
          }
          const mode = modes.find(
            (item) => `${item.width}x${item.height}` === value,
          );
          if (mode) {
            resolutionRestored.current = true;
            lastAutoResize.current = "";
            setAutoResolution(false);
            updatePreferences({ resolution: mode });
            triggerResize(mode.width, mode.height);
          }
        }}
        items={[
          ...(customResolutionSupported
            ? [
                {
                  id: "auto",
                  label: sample
                    ? `跟随窗口 (${sample.width} × ${sample.height})`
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
    );
  }

  function renderScaleChoice() {
    if (
      customResolutionSupported &&
      autoResolution &&
      entry.ticket.writeControl &&
      modes.length > 0
    ) {
      return null;
    }
    return (
      <Choice
        compact
        label="显示比例"
        value={scale}
        onChange={(value) => {
          const mode = value === "native" ? "native" : "fit";
          updatePreferences({ scale: mode });
          session.current?.setScaleMode(mode);
        }}
        items={[
          { id: "fit", label: "适应大小" },
          { id: "native", label: "原始大小" },
        ]}
      />
    );
  }

  function renderAudioButton() {
    if (audioState === "unsupported") return null;
    return (
      <Button
        variant="tertiary"
        isDisabled={ended || audioState === "unavailable"}
        onPress={() => {
          if (audioState === "blocked") {
            session.current?.unlockAudio();
            return;
          }
          const nextMuted = audioState !== "muted";
          updatePreferences({ muted: nextMuted });
          session.current?.setAudioMuted(nextMuted);
          if (!nextMuted) session.current?.unlockAudio();
        }}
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
    );
  }

  return (
    <div
      ref={root}
      className={`bg-surface flex min-h-0 min-w-0 max-w-full flex-col overflow-hidden outline-none fullscreen:h-dvh ${
        immersive ? "fixed inset-0 z-50 h-dvh w-screen" : "absolute inset-0"
      } ${
        visible
          ? `visible ${immersive ? "z-50" : "z-10"}`
          : "invisible pointer-events-none z-0"
      }`}
      style={
        immersive
          ? {
              paddingTop: "env(safe-area-inset-top)",
              paddingBottom: "env(safe-area-inset-bottom)",
            }
          : undefined
      }
      aria-hidden={!visible}
    >
      <div
        className="flex shrink-0 flex-wrap items-center gap-1.5 px-3 py-1.5 max-md:flex-nowrap max-md:overflow-x-auto max-md:px-2 [scrollbar-width:none] [&::-webkit-scrollbar]:hidden"
        hidden={isFullscreen}
      >
        {entry.ticket.writeControl && (
          <>
            <Dropdown>
              <Button variant="tertiary" isDisabled={ended}>
                快捷键
              </Button>
              <Dropdown.Popover
                placement="bottom start"
                className="desktop-menu"
              >
                <Dropdown.Menu
                  onAction={(key) => {
                    const shortcut = desktopShortcuts.find(
                      (item) => item.id === key,
                    );
                    if (shortcut) {
                      session.current?.shortcut(shortcut.id);
                      requestAnimationFrame(() => canvas.current?.focus());
                    }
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
            {isMobileToolbar && (
              <>
                <Button
                  variant="tertiary"
                  isDisabled={ended}
                  onPress={toggleTouchMode}
                  aria-label="切换触控模式"
                >
                  <Icon
                    name={touchMode === "trackpad" ? "location-arrow" : "hand"}
                    className="size-4"
                  />
                  <span>{touchMode === "trackpad" ? "触控板" : "直触"}</span>
                </Button>
                <Button
                  variant={keyboardOpen ? "primary" : "tertiary"}
                  isDisabled={ended}
                  onPress={() => setKeyboardOpen((open) => !open)}
                  aria-label="切换虚拟键盘"
                >
                  <Icon name="keyboard" className="size-4" />
                  <span className="max-sm:hidden">键盘</span>
                </Button>
              </>
            )}
          </>
        )}
        {isMobileToolbar && (
          <>
            <Button
              variant={canvasLocked ? "primary" : "tertiary"}
              isDisabled={ended}
              onPress={toggleCanvasLocked}
              aria-label={
                canvasLocked ? "解除画布锁定" : "锁定画布以便双指滚动"
              }
            >
              <Icon
                name={canvasLocked ? "lock" : "lock-open"}
                className="size-4"
              />
            </Button>
            {zoomed && (
              <Button
                variant="tertiary"
                onPress={() => session.current?.resetViewport()}
                aria-label="重置画面缩放"
              >
                <Icon name="magnifier-minus" className="size-4" />
                <span>{`${viewportScale.toFixed(1)}×`}</span>
              </Button>
            )}
          </>
        )}
        {!isMobileToolbar && (
          <>
            {renderResolutionChoice()}
            {renderScaleChoice()}
            <DesktopStatsBadge sample={sample} bitrate={bitrate} />
          </>
        )}
        <div className="flex-1" />
        {!isMobileToolbar && renderAudioButton()}
        <SessionFilesButton disabled={ended} resetKey={entry.ticket.id}>
          <DesktopFilesPanel
            deviceId={entry.device.id}
            sessionId={entry.ticket.id}
            writeControl={entry.ticket.writeControl}
            platform={entry.device.platform}
          />
        </SessionFilesButton>
        <Button variant="tertiary" onPress={toggleFullscreen}>
          <Icon name="arrows-expand" className="size-4" />
          <span className="max-sm:hidden">全屏</span>
        </Button>
        {!isMobileToolbar ? (
          <SessionRestartControl
            deviceId={entry.device.id}
            deviceName={entry.device.name}
            platform={entry.device.platform}
            canRestart={canRestart}
            disabled={ended}
            resetKey={entry.ticket.id}
          />
        ) : (
          <Popover>
            <Button variant="tertiary" aria-label="更多会话设置">
              <Icon name="ellipsis" className="size-4" />
            </Button>
            <Popover.Content
              placement="bottom end"
              className="w-[min(17rem,calc(100vw-2rem))] max-w-none"
            >
              <Popover.Dialog className="flex flex-col gap-2.5 p-3">
                <DesktopStatsBadge sample={sample} bitrate={bitrate} />
                {renderResolutionChoice()}
                {renderScaleChoice()}
                <div className="flex flex-wrap items-center gap-1.5">
                  {renderAudioButton()}
                  <SessionRestartControl
                    deviceId={entry.device.id}
                    deviceName={entry.device.name}
                    platform={entry.device.platform}
                    canRestart={canRestart}
                    disabled={ended}
                    resetKey={entry.ticket.id}
                  />
                </div>
              </Popover.Dialog>
            </Popover.Content>
          </Popover>
        )}
        <Button variant="tertiary" onPress={onClose}>
          关闭
        </Button>
      </div>
      <div
        ref={viewport}
        className="relative flex min-h-0 min-w-0 w-full max-w-full flex-1 overflow-hidden bg-[#111317] outline-none data-[scale=native]:overflow-auto"
        data-desktop-viewport
        data-scale={scale}
      >
        <div className="relative m-auto h-full w-full flex-none [&>canvas]:block [&>canvas]:h-full [&>canvas]:w-full [&>canvas]:outline-none">
          <canvas
            ref={canvas}
            tabIndex={entry.ticket.writeControl ? 0 : -1}
            aria-label={`${entry.device.name} 远程画面`}
          />
        </div>
        {dragHold.active && (
          <div
            className="pointer-events-none fixed z-30 size-9 -translate-x-1/2 -translate-y-1/2 rounded-full border-2 border-white/80 bg-blue-500/25 shadow-lg"
            style={{ left: `${dragHold.x}px`, top: `${dragHold.y}px` }}
            aria-hidden="true"
          />
        )}
        {resizingTarget && !ended && sample?.width && (
          <div className="pointer-events-none absolute inset-0 flex items-center justify-center bg-[#111317]/35 backdrop-blur-md">
            <div className="flex items-center gap-2.5 rounded-full border border-white/15 bg-black/55 px-4 py-2 text-xs font-medium text-white shadow-lg backdrop-blur-md">
              <span className="size-3.5 animate-spin rounded-full border-2 border-white/25 border-t-white" />
              <span>
                {`正在适配 ${resizingTarget.width} × ${resizingTarget.height}`}
              </span>
            </div>
          </div>
        )}
        {(ended || !sample?.width) && (
          <div
            className="absolute inset-0 flex flex-col items-center justify-center gap-4 bg-[#111317] text-sm text-zinc-300"
            role="status"
          >
            <Icon name="display" className="size-8" />
            <p>{status}</p>
          </div>
        )}
        {isFullscreen && visible && (
          <ImmersiveFloatingCapsule
            touchMode={touchMode}
            writeControl={entry.ticket.writeControl}
            zoomed={zoomed}
            keyboardOpen={keyboardOpen}
            onToggleTouchMode={toggleTouchMode}
            onToggleKeyboard={() => setKeyboardOpen((open) => !open)}
            onResetZoom={() => session.current?.resetViewport()}
            onExitFullscreen={toggleFullscreen}
          />
        )}
      </div>
      {visible && entry.ticket.writeControl && (
        <DesktopSoftKeyboardBar
          open={keyboardOpen}
          disabled={ended}
          modifiers={stickyModifiers}
          onClose={() => setKeyboardOpen(false)}
          onToggleModifier={(codeName, state) =>
            session.current?.setVirtualModifier(codeName, state)
          }
          onTapKey={(codeName) => session.current?.tapVirtualKey(codeName)}
          onText={(text) => session.current?.sendText(text)}
        />
      )}

      {verification && (
        <Dialog
          title={
            verification === "totp" ? "动态码重连验证" : "Telegram 重连验证"
          }
          onClose={() => {
            reconnect.current?.stop();
            setVerification(null);
            setStatus("自动重连已取消");
          }}
          busy={busy}
        >
          <form className="flex flex-col gap-3" onSubmit={verifyReconnect}>
            <Notice>{error}</Notice>
            <p className="text-sm">{status}</p>
            {verification === "totp" && (
              <Field
                label="动态验证码"
                value={code}
                onChange={setCode}
                required
                minLength={6}
                maxLength={6}
                pattern="[0-9]{6}"
                autoComplete="one-time-code"
                inputMode="numeric"
                name="verification_code"
              />
            )}
            <FormActions
              busy={busy || !!approvalId}
              onCancel={() => {
                reconnect.current?.stop();
                setVerification(null);
                setStatus("自动重连已取消");
              }}
              label={
                verification === "totp"
                  ? "验证并连接"
                  : approvalId
                    ? "等待验证"
                    : "发送验证"
              }
            />
          </form>
        </Dialog>
      )}
    </div>
  );
}

const DesktopStatsBadge = memo(function DesktopStatsBadge({
  sample,
  bitrate,
}: {
  sample: DesktopPerformance | null;
  bitrate: number;
}) {
  return (
    <div className="text-muted flex shrink-0 flex-wrap items-center gap-2 p-0 text-xs max-md:gap-1">
      <span>
        {`${(sample?.framesPerSecond ?? 0).toFixed(0)} FPS · ${(bitrate / 1000000).toFixed(1)} Mbps`}
      </span>
    </div>
  );
});
