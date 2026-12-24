import "@xterm/xterm/css/xterm.css";
import { FitAddon } from "@xterm/addon-fit";
import { Terminal } from "@xterm/xterm";
import { Button, toast } from "@heroui/react";
import { useEffect, useRef, useState } from "react";
import {
  SessionFilesButton,
  SessionRestartControl,
} from "../../components/session_actions";
import { restartPermission } from "../../modules/devices/device.service";
import { closeSession } from "../../modules/sessions/session.service";
import { SessionFilesPanel } from "../desktop/files.panel";
import { TerminalSession } from "../../sessions/terminal/terminal.session";
import { copyText, readClipboardText } from "../../lib/clipboard";
import { resolveTerminalKeyAction } from "../../sessions/terminal/terminal_input.protocol";
import type { TerminalStatus } from "../../sessions/terminal/terminal.types";
import { useSessions, type SessionEntry } from "../../store/sessions";

type TerminalEntry = Extract<SessionEntry, { kind: "terminal" }>;

interface NavigatorKeyboardLock {
  lock?(keyCodes?: string[]): Promise<void>;
  unlock?(): void;
}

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
  const { markTerminalEnded } = useSessions();

  const [statusKind, setStatusKind] = useState<TerminalStatus>("connecting");
  const [statusText, setStatusText] = useState("正在建立加密终端…");
  const [fontSize, setFontSize] = useState(14);
  const fontSizeRef = useRef(fontSize);
  fontSizeRef.current = fontSize;
  const skipInitialFontFitRef = useRef(true);
  const keyboardLockedRef = useRef(false);
  const [canRestart, setCanRestart] = useState(false);

  const ended = statusKind === "exited" || statusKind === "disconnected";

  useEffect(() => {
    if (ended) markTerminalEnded(entry.ticket.id);
  }, [ended, entry.ticket.id, markTerminalEnded]);

  useEffect(() => {
    const syncFullscreen = () => {
      const active = document.fullscreenElement === rootRef.current;
      const keyboard = (
        navigator as Navigator & { keyboard?: NavigatorKeyboardLock }
      ).keyboard;
      if (active) {
        if (!keyboardLockedRef.current && keyboard?.lock) {
          keyboardLockedRef.current = true;
          void keyboard.lock(["KeyW", "KeyT", "KeyN"]).catch(() => {
            keyboardLockedRef.current = false;
          });
        }
      } else if (keyboardLockedRef.current) {
        keyboardLockedRef.current = false;
        keyboard?.unlock?.();
      }
    };
    document.addEventListener("fullscreenchange", syncFullscreen);
    syncFullscreen();
    return () => {
      document.removeEventListener("fullscreenchange", syncFullscreen);
      if (keyboardLockedRef.current) {
        keyboardLockedRef.current = false;
        const keyboard = (
          navigator as Navigator & { keyboard?: NavigatorKeyboardLock }
        ).keyboard;
        keyboard?.unlock?.();
      }
    };
  }, []);

  useEffect(() => {
    const container = containerRef.current;
    if (!container) return;
    let live = true;
    const isMac = /Mac|iPhone|iPad|iPod/i.test(navigator.platform);

    const terminal = new Terminal({
      cursorBlink: true,
      fontSize: fontSizeRef.current,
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
      session.sendInput(data);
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
        void copyText(selected).then((ok) => {
          if (!ok && live) toast.danger("浏览器未授予剪贴板写入权限");
        });
        terminal.clearSelection();
        return false;
      }
      if (action === "paste-clipboard") {
        event.preventDefault();
        void readClipboardText().then((text) => {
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
      void closeSession(entry.ticket.id).catch(() => {});
    };
  }, [entry.ticket, entry.device.id]);

  useEffect(() => {
    if (skipInitialFontFitRef.current) {
      skipInitialFontFitRef.current = false;
      return;
    }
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

  return (
    <div
      ref={rootRef}
      className={`bg-surface absolute inset-0 flex min-h-0 min-w-0 max-w-full flex-col overflow-hidden outline-none fullscreen:h-dvh ${
        visible ? "visible z-10" : "invisible pointer-events-none z-0"
      }`}
      aria-hidden={!visible}
    >
      <div className="flex shrink-0 flex-wrap items-center gap-1.5 px-3 py-1.5 max-md:px-2">
        <span className="text-sm font-medium">{entry.device.name}</span>
        <span className="text-muted text-xs">
          {entry.device.platform === "linux-x64" ? "Linux" : "Windows"} ·{" "}
          {statusText}
        </span>
        <div className="flex-1" />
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
          <SessionFilesPanel
            deviceId={entry.device.id}
            sessionId={entry.ticket.id}
            writeControl={entry.device.writeControl}
            platform={entry.device.platform}
          />
        </SessionFilesButton>
        <Button
          variant="tertiary"
          onPress={() => {
            const action = document.fullscreenElement
              ? document.exitFullscreen()
              : rootRef.current?.requestFullscreen();
            void action?.catch(() => toast.danger("浏览器无法进入全屏"));
          }}
        >
          全屏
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
        className="relative min-h-0 min-w-0 flex-1 bg-[#111317] p-2"
        onMouseDown={() => terminalRef.current?.focus()}
      >
        <div
          ref={containerRef}
          className="h-full w-full overflow-hidden"
          aria-label={`${entry.device.name} 交互式终端`}
        />
      </div>
    </div>
  );
}
