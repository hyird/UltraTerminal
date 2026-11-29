import "@xterm/xterm/css/xterm.css";
import { FitAddon } from "@xterm/addon-fit";
import { Terminal } from "@xterm/xterm";
import { Button, toast } from "@heroui/react";
import { useEffect, useRef, useState } from "react";
import { Icon } from "../../components/icon";
import {
  SessionFilesButton,
  SessionRestartControl,
} from "../../components/session_actions";
import { closeDesktop, restartPermission } from "../devices/device.service";
import { DesktopFilesPanel } from "../desktop/files.panel";
import { useVisualViewportBottomOffset } from "../desktop/mobile_controls";
import { TerminalSession } from "../../sessions/terminal/terminal.session";
import {
  copyTerminalText,
  readTerminalText,
} from "../../sessions/terminal/terminal_clipboard.service";
import {
  encodeModifiedTerminalInput,
  encodeTerminalAccessoryKey,
  resolveTerminalKeyAction,
} from "../../sessions/terminal/terminal_input.protocol";
import type { TerminalStatus } from "../../sessions/terminal/terminal.types";
import { useDesktops, type SessionEntry } from "../../store/desktops";

type TerminalEntry = Extract<SessionEntry, { kind: "terminal" }>;
type ModifierLatch = "off" | "oneshot" | "locked";

interface NavigatorKeyboardLock {
  lock?(keyCodes?: string[]): Promise<void>;
  unlock?(): void;
}

const terminalAccessoryKeys = [
  { id: "esc", label: "Esc" },
  { id: "tab", label: "Tab" },
  { id: "left", label: "←" },
  { id: "up", label: "↑" },
  { id: "down", label: "↓" },
  { id: "right", label: "→" },
  { id: "home", label: "Home" },
  { id: "end", label: "End" },
  { id: "pgup", label: "PgUp" },
  { id: "pgdn", label: "PgDn" },
  { id: ":", label: ":" },
  { id: "/", label: "/" },
  { id: "-", label: "-" },
  { id: "|", label: "|" },
  { id: "~", label: "~" },
  { id: "ctrl-c", label: "^C" },
  { id: "ctrl-d", label: "^D" },
  { id: "ctrl-w", label: "^W" },
  { id: "ctrl-v", label: "^V" },
  { id: "ctrl-z", label: "^Z" },
] as const;

export function TerminalPanel({
  entry,
  visible,
  onClose,
}: {
  entry: TerminalEntry;
  visible: boolean;
  onClose: () => void;
}) {
  const rootRef = useRef<HTMLDivElement>(null);
  const containerRef = useRef<HTMLDivElement>(null);
  const terminalRef = useRef<Terminal | null>(null);
  const fitRef = useRef<FitAddon | null>(null);
  const sessionRef = useRef<TerminalSession | null>(null);
  const { markTerminalEnded } = useDesktops();

  const [statusKind, setStatusKind] = useState<TerminalStatus>("connecting");
  const [statusText, setStatusText] = useState("正在建立加密终端…");
  const [fontSize, setFontSize] = useState(14);
  const [canRestart, setCanRestart] = useState(false);
  const [fullscreen, setFullscreen] = useState(false);
  const [immersive, setImmersive] = useState(false);
  const [isMobileUi, setIsMobileUi] = useState(() =>
    typeof window !== "undefined"
      ? (window.matchMedia?.("(pointer: coarse), (max-width: 767px)").matches ??
        false)
      : false,
  );
  const [accessoryBarOpen, setAccessoryBarOpen] = useState(() =>
    typeof window !== "undefined"
      ? (window.matchMedia?.("(pointer: coarse), (max-width: 767px)").matches ??
        false)
      : false,
  );
  const [ctrlLatch, setCtrlLatch] = useState<ModifierLatch>("off");
  const [altLatch, setAltLatch] = useState<ModifierLatch>("off");
  const ctrlLatchRef = useRef(ctrlLatch);
  ctrlLatchRef.current = ctrlLatch;
  const altLatchRef = useRef(altLatch);
  altLatchRef.current = altLatch;
  const bottomOffset = useVisualViewportBottomOffset(
    visible && accessoryBarOpen,
  );

  const ended = statusKind === "exited" || statusKind === "disconnected";
  const isFullscreen = fullscreen || immersive;

  useEffect(() => {
    if (ended) markTerminalEnded(entry.ticket.id);
  }, [ended, entry.ticket.id, markTerminalEnded]);

  useEffect(() => {
    if (typeof window === "undefined" || !window.matchMedia) return;
    const query = window.matchMedia("(pointer: coarse), (max-width: 767px)");
    const update = () => {
      setIsMobileUi(query.matches);
      if (query.matches) setAccessoryBarOpen(true);
    };
    update();
    query.addEventListener("change", update);
    return () => query.removeEventListener("change", update);
  }, []);

  useEffect(() => {
    const syncFullscreen = () => {
      const active = document.fullscreenElement === rootRef.current;
      setFullscreen(active);
      const keyboard = (
        navigator as Navigator & { keyboard?: NavigatorKeyboardLock }
      ).keyboard;
      if (active) {
        void keyboard?.lock?.(["KeyW", "KeyT", "KeyN"]).catch(() => {});
      } else {
        keyboard?.unlock?.();
      }
    };
    document.addEventListener("fullscreenchange", syncFullscreen);
    syncFullscreen();
    return () => {
      document.removeEventListener("fullscreenchange", syncFullscreen);
      const keyboard = (
        navigator as Navigator & { keyboard?: NavigatorKeyboardLock }
      ).keyboard;
      keyboard?.unlock?.();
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
    const container = containerRef.current;
    if (!container) return;
    let live = true;
    const isMac = /Mac|iPhone|iPad|iPod/i.test(navigator.platform);

    const terminal = new Terminal({
      cursorBlink: true,
      fontSize: 14,
      macOptionIsMeta: true,
      macOptionClickForcesSelection: true,
      fontFamily:
        '"JetBrainsMono Nerd Font Mono", "Maple Mono NF CN", ui-monospace, SFMono-Regular, Menlo, Monaco, Consolas, monospace',
      theme: {
        background: "#111317",
        foreground: "#e4e4e7",
        cursor: "#e4e4e7",
        scrollbarSliderBackground: "rgba(228, 228, 231, 0.22)",
        scrollbarSliderHoverBackground: "rgba(228, 228, 231, 0.4)",
        scrollbarSliderActiveBackground: "rgba(228, 228, 231, 0.55)",
      },
      scrollback: 5000,
    });
    const fit = new FitAddon();
    terminal.loadAddon(fit);
    terminal.open(container);
    try {
      fit.fit();
    } catch {
      // Ignore initial fit when mounted while hidden.
    }
    terminal.focus();
    terminalRef.current = terminal;
    fitRef.current = fit;

    const session = new TerminalSession(
      entry.ticket,
      {
        onStatus: (nextStatus, detail) => {
          if (!live) return;
          setStatusKind(nextStatus);
          if (detail) setStatusText(detail);
        },
        onData: (bytes) => {
          terminal.write(bytes);
        },
        onExit: (exitCode) => {
          terminal.writeln(`\r\n[进程已退出，退出码 ${exitCode}]`);
        },
        onError: (message) => {
          if (live) setStatusText(message);
        },
      },
      { columns: terminal.cols || 80, rows: terminal.rows || 24 },
    );
    sessionRef.current = session;

    const dataDisposable = terminal.onData((data) => {
      const ctrl = ctrlLatchRef.current !== "off";
      const alt = altLatchRef.current !== "off";
      const encoded =
        ctrl || alt ? encodeModifiedTerminalInput(data, ctrl, alt) : data;
      session.sendInput(encoded);
      if (ctrlLatchRef.current === "oneshot") setCtrlLatch("off");
      if (altLatchRef.current === "oneshot") setAltLatch("off");
    });
    const resizeDisposable = terminal.onResize(({ cols, rows }) => {
      session.resize(cols, rows);
    });
    terminal.attachCustomKeyEventHandler((event) => {
      const action = resolveTerminalKeyAction(event, {
        isMac,
        hasSelection: terminal.hasSelection(),
      });
      if (action === "copy") {
        event.preventDefault();
        const selected = terminal.getSelection();
        void copyTerminalText(selected).then((ok) => {
          if (!ok && live) toast.danger("浏览器未授予剪贴板写入权限");
        });
        terminal.clearSelection();
        return false;
      }
      if (action === "paste-clipboard") {
        event.preventDefault();
        void readTerminalText().then((text) => {
          if (!live) return;
          if (text === null) {
            toast.info("请使用 Shift+Insert 或浏览器原生粘贴");
            return;
          }
          if (text) terminal.paste(text);
        });
        return false;
      }
      if (action === "paste-native") {
        return false;
      }
      if (action === "clear") {
        event.preventDefault();
        terminal.clear();
        return false;
      }
      if (action === "pass-prevent") {
        event.preventDefault();
        return true;
      }
      return true;
    });

    let resizeFrame = 0;
    const observer = new ResizeObserver(() => {
      cancelAnimationFrame(resizeFrame);
      resizeFrame = requestAnimationFrame(() => {
        if (!live) return;
        const rect = container.getBoundingClientRect();
        if (rect.width <= 0 || rect.height <= 0) return;
        try {
          fit.fit();
        } catch {
          // Ignore fit attempts when hidden or collapsed.
        }
      });
    });
    observer.observe(container);

    void restartPermission(entry.device.id)
      .then((allowed) => {
        if (live) setCanRestart(allowed);
      })
      .catch(() => {});

    return () => {
      live = false;
      cancelAnimationFrame(resizeFrame);
      observer.disconnect();
      dataDisposable.dispose();
      resizeDisposable.dispose();
      session.close(false);
      sessionRef.current = null;
      fitRef.current = null;
      terminalRef.current = null;
      terminal.dispose();
      void closeDesktop(entry.ticket.id).catch(() => {});
    };
  }, [entry.ticket, entry.device.id]);

  useEffect(() => {
    const terminal = terminalRef.current;
    const fit = fitRef.current;
    if (!terminal || !fit) return;
    terminal.options.fontSize = fontSize;
    try {
      fit.fit();
      sessionRef.current?.resize(terminal.cols, terminal.rows);
    } catch {
      // Ignore layout updates while hidden.
    }
  }, [fontSize]);

  useEffect(() => {
    if (!visible) return;
    const frame = requestAnimationFrame(() => {
      try {
        fitRef.current?.fit();
      } catch {
        // Ignore layout updates during mount.
      }
      terminalRef.current?.focus();
    });
    return () => cancelAnimationFrame(frame);
  }, [visible]);

  function cycleLatch(
    current: ModifierLatch,
    setter: (next: ModifierLatch) => void,
  ) {
    setter(
      current === "off" ? "oneshot" : current === "oneshot" ? "locked" : "off",
    );
  }

  function sendAccessory(keyId: string) {
    if (ended) return;
    const ctrl = ctrlLatch !== "off";
    const alt = altLatch !== "off";
    const bytes = encodeTerminalAccessoryKey(keyId, ctrl, alt);
    sessionRef.current?.sendInput(bytes);
    if (ctrlLatch === "oneshot") setCtrlLatch("off");
    if (altLatch === "oneshot") setAltLatch("off");
    terminalRef.current?.focus();
  }

  function pasteFromAccessory() {
    if (ended) return;
    void readTerminalText().then((text) => {
      if (text === null) {
        toast.info("请长按终端区域使用系统粘贴，或按 Shift+Insert");
        return;
      }
      if (text) terminalRef.current?.paste(text);
      terminalRef.current?.focus();
    });
  }

  function toggleFullscreen() {
    if (document.fullscreenElement === rootRef.current) {
      void document.exitFullscreen().catch(() => {});
      return;
    }
    if (immersive) {
      setImmersive(false);
      return;
    }
    if (rootRef.current?.requestFullscreen) {
      void rootRef.current.requestFullscreen().catch(() => setImmersive(true));
      return;
    }
    setImmersive(true);
  }

  return (
    <div
      ref={rootRef}
      className={`bg-surface flex min-h-0 min-w-0 max-w-full flex-col overflow-hidden outline-none fullscreen:h-dvh ${
        immersive ? "fixed inset-0 z-50 h-dvh w-screen" : "absolute inset-0"
      } ${
        visible
          ? `visible ${immersive ? "z-50" : "z-10"}`
          : "invisible pointer-events-none z-0"
      }`}
      style={{
        paddingTop: immersive ? "env(safe-area-inset-top)" : undefined,
        paddingBottom: bottomOffset
          ? `${bottomOffset}px`
          : immersive
            ? "env(safe-area-inset-bottom)"
            : undefined,
      }}
      aria-hidden={!visible}
    >
      <div className="flex shrink-0 flex-wrap items-center gap-1.5 px-3 py-1.5 max-md:flex-nowrap max-md:overflow-x-auto max-md:px-2 [scrollbar-width:none] [&::-webkit-scrollbar]:hidden">
        <span className="shrink-0 text-sm font-medium">
          {entry.device.name}
        </span>
        <span className="text-muted shrink-0 text-xs max-sm:hidden">
          {entry.device.platform === "linux-x64" ? "Linux" : "Windows"} ·{" "}
          {statusText}
        </span>
        <div className="flex-1" />
        {!isMobileUi && (
          <>
            <Button
              variant="tertiary"
              size="sm"
              isDisabled={fontSize <= 11}
              onPress={() => {
                setFontSize((size) => Math.max(11, size - 1));
                terminalRef.current?.focus();
              }}
            >
              A-
            </Button>
            <Button
              variant="tertiary"
              size="sm"
              isDisabled={fontSize >= 24}
              onPress={() => {
                setFontSize((size) => Math.min(24, size + 1));
                terminalRef.current?.focus();
              }}
            >
              A+
            </Button>
          </>
        )}
        <Button
          variant={accessoryBarOpen ? "primary" : "tertiary"}
          onPress={() => {
            setAccessoryBarOpen((open) => !open);
            terminalRef.current?.focus();
          }}
          aria-label="切换终端快捷按键栏"
        >
          <Icon name="keyboard" className="size-4" />
          <span className="max-sm:hidden">按键栏</span>
        </Button>
        <Button
          variant="tertiary"
          onPress={() => {
            terminalRef.current?.clear();
            terminalRef.current?.focus();
          }}
        >
          清屏
        </Button>
        <SessionFilesButton disabled={ended} resetKey={entry.ticket.id}>
          <DesktopFilesPanel
            deviceId={entry.device.id}
            sessionId={entry.ticket.id}
            writeControl={entry.device.writeControl}
            platform={entry.device.platform}
          />
        </SessionFilesButton>
        <Button variant="tertiary" onPress={toggleFullscreen}>
          <Icon
            name={isFullscreen ? "collapse-fullscreen" : "arrows-expand"}
            className="size-4"
          />
          <span className="max-sm:hidden">
            {isFullscreen ? "退出" : "全屏"}
          </span>
        </Button>
        <SessionRestartControl
          deviceId={entry.device.id}
          deviceName={entry.device.name}
          platform={entry.device.platform}
          canRestart={canRestart}
          disabled={ended}
          resetKey={entry.ticket.id}
          sessionLabel="终端会话"
        />
        <Button variant="tertiary" onPress={onClose}>
          关闭
        </Button>
      </div>
      <div
        className="relative min-h-0 min-w-0 flex-1 bg-[#111317] p-2 max-md:p-1"
        onPointerDown={() => terminalRef.current?.focus()}
      >
        <div
          ref={containerRef}
          className="h-full w-full overflow-hidden"
          aria-label={`${entry.device.name} 交互式终端`}
        />
      </div>
      {accessoryBarOpen && (
        <div
          className="flex shrink-0 items-center gap-1 overflow-x-auto border-t border-white/10 bg-[#181b20] px-2 py-1.5 text-xs text-zinc-100 [scrollbar-width:none] [&::-webkit-scrollbar]:hidden"
          onPointerDown={(event) => event.preventDefault()}
        >
          <button
            type="button"
            disabled={ended}
            onPointerDown={(e) => e.preventDefault()}
            onClick={() => cycleLatch(ctrlLatch, setCtrlLatch)}
            className={`shrink-0 rounded px-2.5 py-1.5 font-medium disabled:opacity-40 ${
              ctrlLatch === "locked"
                ? "bg-blue-500 text-white ring-1 ring-blue-300"
                : ctrlLatch === "oneshot"
                  ? "bg-blue-600/80 text-white"
                  : "bg-white/10 text-zinc-200 active:bg-white/25"
            }`}
            title="单击单次生效，双击持续锁定"
          >
            {ctrlLatch === "locked" ? "Ctrl·锁" : "Ctrl"}
          </button>
          <button
            type="button"
            disabled={ended}
            onPointerDown={(e) => e.preventDefault()}
            onClick={() => cycleLatch(altLatch, setAltLatch)}
            className={`shrink-0 rounded px-2.5 py-1.5 font-medium disabled:opacity-40 ${
              altLatch === "locked"
                ? "bg-blue-500 text-white ring-1 ring-blue-300"
                : altLatch === "oneshot"
                  ? "bg-blue-600/80 text-white"
                  : "bg-white/10 text-zinc-200 active:bg-white/25"
            }`}
            title="单击单次生效，双击持续锁定"
          >
            {altLatch === "locked" ? "Alt·锁" : "Alt"}
          </button>
          {terminalAccessoryKeys.map((item) => (
            <button
              key={item.id}
              type="button"
              disabled={ended}
              onPointerDown={(e) => e.preventDefault()}
              onClick={() => sendAccessory(item.id)}
              className="shrink-0 rounded bg-white/10 px-2.5 py-1.5 font-medium text-zinc-100 active:bg-white/25 disabled:opacity-40"
            >
              {item.label}
            </button>
          ))}
          <button
            type="button"
            disabled={ended}
            onPointerDown={(e) => e.preventDefault()}
            onClick={pasteFromAccessory}
            className="shrink-0 rounded bg-white/10 px-2.5 py-1.5 font-medium text-zinc-100 active:bg-white/25 disabled:opacity-40"
          >
            粘贴
          </button>
        </div>
      )}
    </div>
  );
}
