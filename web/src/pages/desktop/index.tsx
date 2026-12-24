import { useCallback, useEffect, useRef, useState } from "react";
import { ToggleButton, ToggleButtonGroup, toast } from "@heroui/react";
import { useLocation } from "react-router";
import { failureText } from "../../components/form";
import { Icon } from "../../components/icon";
import { useSessions, type SessionEntry } from "../../store/sessions";
import { useAuth } from "../../store/auth";
import {
  loadDesktopPreferences,
  saveDesktopPreferences,
  type DesktopPreferences,
} from "../../modules/desktop/preferences.service";
import { DesktopSession } from "../../sessions/desktop/desktop.session";
import type { DesktopAudioState } from "../../sessions/desktop/audio.session";
import { restartPermission } from "../../modules/devices/device.service";
import { closeSession } from "../../modules/sessions/session.service";
import { DesktopReconnect } from "../../modules/desktop/reconnect.service";
import { requestApproval } from "../../modules/identity/identity.service";
import { useApprovals } from "../../store/devices";
import { TerminalPanel } from "../terminal";
import { DesktopReconnectDialog } from "./reconnect_dialog";
import { DesktopTelemetryStore, DesktopToolbar } from "./toolbar";

type DesktopOnlyEntry = Extract<SessionEntry, { kind: "desktop" }>;

export function SessionWorkspace() {
  const { pathname } = useLocation();
  const { entries, active, close } = useSessions();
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
export function SessionTabs() {
  const { entries, active, activate } = useSessions();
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
  const telemetry = useRef(new DesktopTelemetryStore()).current;
  const [fullscreen, setFullscreen] = useState(false);
  const [status, setStatus] = useState("正在建立加密连接…");
  const [ended, setEnded] = useState(false);
  const userId = useAuth().user?.id ?? "";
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
  const audioStateRef = useRef(audioState);
  audioStateRef.current = audioState;
  const updatePreferences = useCallback(
    (change: Partial<DesktopPreferences>) => {
      const next = { ...latestPreferences.current, ...change };
      latestPreferences.current = next;
      saveDesktopPreferences(userId, entry.device.id, next);
      setPreferences(next);
    },
    [userId, entry.device.id],
  );
  const [modes, setModes] = useState<{ width: number; height: number }[]>([]);
  const modesRef = useRef(modes);
  modesRef.current = modes;
  const [customResolutionSupported, setCustomResolutionSupported] =
    useState(false);
  const customResolutionSupportedRef = useRef(customResolutionSupported);
  customResolutionSupportedRef.current = customResolutionSupported;
  const [displaySize, setDisplaySize] = useState<{
    width: number;
    height: number;
  } | null>(null);
  const displaySizeRef = useRef(displaySize);
  displaySizeRef.current = displaySize;
  const [canRestart, setCanRestart] = useState(false);
  const [autoResolution, setAutoResolution] = useState(
    () =>
      initialPreferences.current.resolution === "auto" ||
      initialPreferences.current.resolution === null,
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
  const triggerResize = useCallback((width: number, height: number) => {
    const target = { width, height };
    resizingTargetRef.current = target;
    setResizingTarget(target);
    clearTimeout(resizingClearTimer.current);
    resizingClearTimer.current = setTimeout(() => {
      resizingTargetRef.current = null;
      setResizingTarget(null);
    }, 4000);
    session.current?.resize(width, height);
  }, []);
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState("");
  const sessions = useSessions();
  const sessionsRef = useRef(sessions);
  sessionsRef.current = sessions;
  const reconnect = useRef<DesktopReconnect | null>(null);
  const [verification, setVerification] = useState<"totp" | "telegram" | null>(
    null,
  );
  const [code, setCode] = useState("");
  const [approvalId, setApprovalId] = useState("");
  const [approvalExpiresAt, setApprovalExpiresAt] = useState(0);
  const approvals = useApprovals();
  const approval = approvals.find((item) => item.id === approvalId);
  const cancelReconnect = useCallback(() => {
    reconnect.current?.stop();
    setVerification(null);
    setCode("");
    setApprovalId("");
    setApprovalExpiresAt(0);
    setError("");
    setStatus("自动重连已取消");
  }, []);
  useEffect(() => {
    const syncFullscreen = () =>
      setFullscreen(document.fullscreenElement === root.current);
    document.addEventListener("fullscreenchange", syncFullscreen);
    syncFullscreen();
    return () =>
      document.removeEventListener("fullscreenchange", syncFullscreen);
  }, []);
  useEffect(() => {
    if (!approvalId || !approvalExpiresAt) return;
    const timer = setTimeout(
      () => {
        setApprovalId("");
        setApprovalExpiresAt(0);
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
      setApprovalExpiresAt(0);
      void reconnect.current?.resume(undefined, approval.id);
    } else if (
      ["denied", "cancelled", "expired", "failed"].includes(approval.state)
    ) {
      setStatus("连接验证未通过或已过期，请重新申请");
      setApprovalId("");
      setApprovalExpiresAt(0);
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
    setDisplaySize(null);
    displaySizeRef.current = null;
    telemetry.reset();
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
          telemetry.reset();
          displaySizeRef.current = null;
          setDisplaySize(null);
          if (!retryable) return;
          reconnect.current = new DesktopReconnect(
            currentTicket.id,
            deviceId,
            currentTicket.writeControl,
            hadFrame ? 0 : reconnectFailuresRef.current,
            (ticket, failures) =>
              sessionsRef.current.replace(currentTicket.id, ticket, failures),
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
            const shouldAuto = prefRes === "auto" || prefRes === null;
            setAutoResolution(shouldAuto);
            if (shouldAuto) {
              session.current?.setScaleMode("fit");
            }
          }
        },
        (bps) => {
          if (live) telemetry.setBitrate(bps);
        },
        (nextSample) => {
          if (!live) return;
          telemetry.setSample(nextSample);
          if (nextSample.width > 0 && nextSample.height > 0) {
            const prev = displaySizeRef.current;
            if (
              !prev ||
              prev.width !== nextSample.width ||
              prev.height !== nextSample.height
            ) {
              const nextSize = {
                width: nextSample.width,
                height: nextSample.height,
              };
              displaySizeRef.current = nextSize;
              setDisplaySize(nextSize);
            }
          }
        },
        latestMuted.current,
        (nextAudio) => {
          if (live) setAudioState(nextAudio);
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
      telemetry.reset();
      void closeSession(currentTicket.id).catch(() => {});
    };
  }, [entry.ticket, entry.device.id, telemetry]);
  useEffect(() => {
    session.current?.setVisible(visible);
    if (!visible || ended || !entry.ticket.writeControl) return;
    const frame = requestAnimationFrame(() => {
      canvas.current?.focus();
    });
    return () => cancelAnimationFrame(frame);
  }, [visible, ended, entry.ticket.writeControl]);
  useEffect(() => {
    if (resolutionRestored.current || !displaySize || !modes.length) return;
    resolutionRestored.current = true;
    const resolution = initialPreferences.current.resolution;
    if (
      resolution &&
      resolution !== "auto" &&
      modes.some(
        (mode) =>
          mode.width === resolution.width && mode.height === resolution.height,
      ) &&
      (displaySize.width !== resolution.width ||
        displaySize.height !== resolution.height)
    ) {
      session.current?.resize(resolution.width, resolution.height);
    }
  }, [modes, displaySize]);
  useEffect(() => {
    if (
      resizingTarget &&
      displaySize?.width === resizingTarget.width &&
      displaySize?.height === resizingTarget.height
    ) {
      clearTimeout(resizingClearTimer.current);
      resizingTargetRef.current = null;
      setResizingTarget(null);
    }
  }, [resizingTarget, displaySize]);
  const hasDisplaySize = displaySize !== null;
  useEffect(() => {
    if (
      !customResolutionSupported ||
      !autoResolution ||
      !visible ||
      ended ||
      !entry.ticket.writeControl ||
      !hasDisplaySize
    ) {
      return;
    }
    const container = viewport.current;
    if (!container) return;
    let timer: ReturnType<typeof setTimeout> | undefined;
    const dprController = new AbortController();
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
        const current = displaySizeRef.current;
        if (
          width >= 640 &&
          height >= 480 &&
          lastAutoResize.current !== targetKey &&
          (current?.width !== width || current?.height !== height) &&
          (resizingTargetRef.current?.width !== width ||
            resizingTargetRef.current?.height !== height)
        ) {
          lastAutoResize.current = targetKey;
          triggerResize(width, height);
        }
      }, 50);
    };
    const observeDpr = () => {
      if (typeof window.matchMedia !== "function") return;
      const query = window.matchMedia(
        `(resolution: ${window.devicePixelRatio || 1}dppx)`,
      );
      query.addEventListener(
        "change",
        () => {
          schedule();
          observeDpr();
        },
        { once: true, signal: dprController.signal },
      );
    };
    schedule();
    observeDpr();
    const observer = new ResizeObserver(schedule);
    observer.observe(container);
    window.addEventListener("resize", schedule);
    return () => {
      clearTimeout(timer);
      dprController.abort();
      observer.disconnect();
      window.removeEventListener("resize", schedule);
    };
  }, [
    customResolutionSupported,
    autoResolution,
    visible,
    ended,
    entry.ticket.writeControl,
    hasDisplaySize,
    triggerResize,
  ]);
  const handleShortcut = useCallback((id: string) => {
    session.current?.shortcut(id);
    requestAnimationFrame(() => canvas.current?.focus());
  }, []);
  const handleSelectResolution = useCallback(
    (value: string) => {
      if (value === "auto") {
        if (!customResolutionSupportedRef.current) return;
        resolutionRestored.current = true;
        lastAutoResize.current = "";
        setAutoResolution(true);
        session.current?.setScaleMode("fit");
        updatePreferences({ scale: "fit", resolution: "auto" });
        return;
      }
      const mode = modesRef.current.find(
        (item) => `${item.width}x${item.height}` === value,
      );
      if (mode) {
        resolutionRestored.current = true;
        lastAutoResize.current = "";
        setAutoResolution(false);
        updatePreferences({ resolution: mode });
        triggerResize(mode.width, mode.height);
      }
    },
    [triggerResize, updatePreferences],
  );
  const handleSelectScale = useCallback(
    (mode: "fit" | "native") => {
      updatePreferences({ scale: mode });
      session.current?.setScaleMode(mode);
    },
    [updatePreferences],
  );
  const handleToggleAudio = useCallback(() => {
    if (audioStateRef.current === "blocked") {
      session.current?.unlockAudio();
      return;
    }
    const nextMuted = audioStateRef.current !== "muted";
    updatePreferences({ muted: nextMuted });
    session.current?.setAudioMuted(nextMuted);
    if (!nextMuted) session.current?.unlockAudio();
  }, [updatePreferences]);
  const handleToggleFullscreen = useCallback(() => {
    const action = document.fullscreenElement
      ? document.exitFullscreen()
      : root.current?.requestFullscreen();
    void action?.catch(() => toast.danger("浏览器无法进入全屏"));
  }, []);
  return (
    <div
      ref={root}
      className={`bg-surface absolute inset-0 flex min-h-0 min-w-0 max-w-full flex-col overflow-hidden outline-none fullscreen:h-dvh ${
        visible ? "visible z-10" : "invisible pointer-events-none z-0"
      }`}
      aria-hidden={!visible}
    >
      <DesktopToolbar
        deviceId={entry.device.id}
        deviceName={entry.device.name}
        platform={entry.device.platform}
        sessionId={entry.ticket.id}
        writeControl={entry.ticket.writeControl}
        fullscreen={fullscreen}
        ended={ended}
        modes={modes}
        customResolutionSupported={customResolutionSupported}
        autoResolution={autoResolution}
        displaySize={displaySize}
        scale={scale}
        audioState={audioState}
        canRestart={canRestart}
        telemetry={telemetry}
        onShortcut={handleShortcut}
        onSelectResolution={handleSelectResolution}
        onSelectScale={handleSelectScale}
        onToggleAudio={handleToggleAudio}
        onToggleFullscreen={handleToggleFullscreen}
        onClose={onClose}
      />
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
        {resizingTarget && !ended && displaySize && (
          <div className="pointer-events-none absolute inset-0 flex items-center justify-center bg-[#111317]/35 backdrop-blur-md">
            <div className="flex items-center gap-2.5 rounded-full border border-white/15 bg-black/55 px-4 py-2 text-xs font-medium text-white shadow-lg backdrop-blur-md">
              <span className="size-3.5 animate-spin rounded-full border-2 border-white/25 border-t-white" />
              <span>
                {`正在适配 ${resizingTarget.width} × ${resizingTarget.height}`}
              </span>
            </div>
          </div>
        )}
        {(ended || !displaySize) && (
          <div
            className="absolute inset-0 flex flex-col items-center justify-center gap-4 bg-[#111317] text-sm text-zinc-300"
            role="status"
          >
            <Icon name="display" className="size-8" />
            <p>{status}</p>
          </div>
        )}
      </div>

      {verification && (
        <DesktopReconnectDialog
          verification={verification}
          status={status}
          error={error}
          code={code}
          busy={busy}
          approvalId={approvalId}
          onCodeChange={setCode}
          onSubmit={verifyReconnect}
          onCancel={cancelReconnect}
        />
      )}
    </div>
  );
}
