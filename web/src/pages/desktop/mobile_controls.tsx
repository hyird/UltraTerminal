import { useEffect, useRef, useState } from "react";
import { Icon } from "../../components/icon";
import { DesktopImeProxy } from "../../sessions/desktop/input.protocol";
import type {
  VirtualModifierSnapshot,
  VirtualModifierState,
} from "../../sessions/desktop/input.session";
import type { TouchInteractionMode } from "../../sessions/desktop/touch_gesture.protocol";

const modifierKeys = [
  { id: "ControlLeft", label: "Ctrl" },
  { id: "AltLeft", label: "Alt" },
  { id: "ShiftLeft", label: "Shift" },
  { id: "MetaLeft", label: "Win" },
] as const;

const quickKeys = [
  { id: "Escape", label: "Esc" },
  { id: "Tab", label: "Tab" },
  { id: "ArrowLeft", label: "←" },
  { id: "ArrowUp", label: "↑" },
  { id: "ArrowDown", label: "↓" },
  { id: "ArrowRight", label: "→" },
  { id: "Delete", label: "Del" },
  { id: "Home", label: "Home" },
  { id: "End", label: "End" },
  { id: "PageUp", label: "PgUp" },
  { id: "PageDown", label: "PgDn" },
] as const;

const functionKeys = [
  "F1",
  "F2",
  "F3",
  "F4",
  "F5",
  "F6",
  "F7",
  "F8",
  "F9",
  "F10",
  "F11",
  "F12",
] as const;

export function useVisualViewportBottomOffset(active: boolean): number {
  const [bottomOffset, setBottomOffset] = useState(0);
  useEffect(() => {
    if (!active || typeof window === "undefined") {
      setBottomOffset(0);
      return;
    }
    const vv = window.visualViewport;
    if (!vv) {
      setBottomOffset(0);
      return;
    }
    const update = () => {
      const covered = Math.max(
        0,
        Math.round(window.innerHeight - (vv.height + vv.offsetTop)),
      );
      setBottomOffset(covered);
    };
    update();
    vv.addEventListener("resize", update);
    vv.addEventListener("scroll", update);
    return () => {
      vv.removeEventListener("resize", update);
      vv.removeEventListener("scroll", update);
    };
  }, [active]);
  return bottomOffset;
}

export function DesktopSoftKeyboardBar({
  open,
  disabled,
  modifiers,
  onClose,
  onToggleModifier,
  onTapKey,
  onText,
}: {
  open: boolean;
  disabled: boolean;
  modifiers: VirtualModifierSnapshot;
  onClose: () => void;
  onToggleModifier: (codeName: string, state: VirtualModifierState) => void;
  onTapKey: (codeName: string) => void;
  onText: (text: string) => void;
}) {
  const textareaRef = useRef<HTMLTextAreaElement>(null);
  const onTextRef = useRef(onText);
  onTextRef.current = onText;
  const onTapKeyRef = useRef(onTapKey);
  onTapKeyRef.current = onTapKey;
  const imeProxyRef = useRef<DesktopImeProxy | null>(null);
  if (!imeProxyRef.current) {
    imeProxyRef.current = new DesktopImeProxy({
      readValue: () => textareaRef.current?.value ?? "",
      writeValue: (value) => {
        if (textareaRef.current) textareaRef.current.value = value;
      },
      onText: (text) => onTextRef.current(text),
      onTapKey: (codeName) => onTapKeyRef.current(codeName),
    });
  }
  const [showFnRow, setShowFnRow] = useState(false);
  const bottomOffset = useVisualViewportBottomOffset(open);

  useEffect(() => {
    if (!open || disabled) {
      imeProxyRef.current?.reset();
      return;
    }
    const frame = requestAnimationFrame(() => {
      textareaRef.current?.focus({ preventScroll: true });
    });
    return () => cancelAnimationFrame(frame);
  }, [open, disabled]);

  useEffect(() => () => imeProxyRef.current?.reset(), []);

  if (!open) return null;

  function cycleModifier(codeName: string) {
    const current = modifiers[codeName];
    const next: VirtualModifierState =
      current === undefined
        ? "oneshot"
        : current === "oneshot"
          ? "locked"
          : "off";
    onToggleModifier(codeName, next);
  }

  return (
    <>
      <textarea
        ref={textareaRef}
        aria-label="移动端远程输入法代理"
        autoCapitalize="none"
        autoComplete="off"
        autoCorrect="off"
        spellCheck={false}
        enterKeyHint="send"
        className="pointer-events-none fixed left-0 top-0 h-px w-px opacity-0"
        onCompositionStart={() => {
          imeProxyRef.current?.handleCompositionStart();
        }}
        onCompositionEnd={(event) => {
          imeProxyRef.current?.handleCompositionEnd(event.data);
        }}
        onInput={(event) => {
          const nativeEvent = event.nativeEvent as InputEvent;
          imeProxyRef.current?.handleInput({
            isComposing: nativeEvent.isComposing,
            inputType: nativeEvent.inputType,
          });
        }}
        onKeyDown={(event) => {
          imeProxyRef.current?.handleKeyDown({
            key: event.key,
            isComposing: event.nativeEvent.isComposing,
            preventDefault: () => event.preventDefault(),
          });
        }}
        onBlur={() => {
          if (!disabled) imeProxyRef.current?.flushAndClear();
          imeProxyRef.current?.reset();
        }}
      />
      <div
        className="fixed inset-x-0 z-40 border-t border-white/15 bg-[#181b20]/95 px-2 py-1.5 text-xs text-zinc-100 shadow-lg backdrop-blur-md"
        style={{
          bottom: `${bottomOffset}px`,
          paddingBottom:
            bottomOffset === 0
              ? "calc(0.375rem + env(safe-area-inset-bottom))"
              : undefined,
        }}
        onPointerDown={(event) => event.preventDefault()}
      >
        {showFnRow && (
          <div className="mb-1.5 flex items-center gap-1 overflow-x-auto pb-0.5 [scrollbar-width:none] [&::-webkit-scrollbar]:hidden">
            {functionKeys.map((keyName) => (
              <button
                key={keyName}
                type="button"
                disabled={disabled}
                onPointerDown={(e) => e.preventDefault()}
                onClick={() => onTapKey(keyName)}
                className="shrink-0 rounded bg-white/10 px-2.5 py-1.5 font-medium text-zinc-100 active:bg-white/25 disabled:opacity-40"
              >
                {keyName}
              </button>
            ))}
          </div>
        )}
        <div className="flex items-center gap-1 overflow-x-auto [scrollbar-width:none] [&::-webkit-scrollbar]:hidden">
          {modifierKeys.map((item) => {
            const state = modifiers[item.id];
            return (
              <button
                key={item.id}
                type="button"
                disabled={disabled}
                onPointerDown={(e) => e.preventDefault()}
                onClick={() => cycleModifier(item.id)}
                className={`shrink-0 rounded px-2.5 py-1.5 font-medium transition-colors disabled:opacity-40 ${
                  state === "locked"
                    ? "bg-blue-500 text-white ring-1 ring-blue-300"
                    : state === "oneshot"
                      ? "bg-blue-600/80 text-white"
                      : "bg-white/10 text-zinc-200 active:bg-white/25"
                }`}
                title="单击单次生效，双击持续锁定"
              >
                {state === "locked" ? `${item.label}·锁` : item.label}
              </button>
            );
          })}
          <span className="mx-0.5 h-4 w-px shrink-0 bg-white/15" />
          {quickKeys.map((item) => (
            <button
              key={item.id}
              type="button"
              disabled={disabled}
              onPointerDown={(e) => e.preventDefault()}
              onClick={() => onTapKey(item.id)}
              className="shrink-0 rounded bg-white/10 px-2.5 py-1.5 font-medium text-zinc-100 active:bg-white/25 disabled:opacity-40"
            >
              {item.label}
            </button>
          ))}
          <button
            type="button"
            disabled={disabled}
            onPointerDown={(e) => e.preventDefault()}
            onClick={() => setShowFnRow((v) => !v)}
            className={`shrink-0 rounded px-2.5 py-1.5 font-medium ${
              showFnRow ? "bg-white/25 text-white" : "bg-white/10 text-zinc-200"
            }`}
          >
            Fn
          </button>
          <button
            type="button"
            onPointerDown={(e) => e.preventDefault()}
            onClick={() => textareaRef.current?.focus({ preventScroll: true })}
            className="shrink-0 rounded bg-white/10 px-2.5 py-1.5 font-medium text-zinc-100 active:bg-white/25"
          >
            唤起键盘
          </button>
          <button
            type="button"
            aria-label="收起虚拟键盘栏"
            onPointerDown={(e) => e.preventDefault()}
            onClick={onClose}
            className="ml-auto shrink-0 rounded bg-white/10 p-1.5 text-zinc-200 active:bg-white/25"
          >
            <Icon name="xmark" className="size-4" />
          </button>
        </div>
      </div>
    </>
  );
}

export function ImmersiveFloatingCapsule({
  touchMode,
  writeControl,
  zoomed,
  keyboardOpen,
  onToggleTouchMode,
  onToggleKeyboard,
  onResetZoom,
  onExitFullscreen,
}: {
  touchMode: TouchInteractionMode;
  writeControl: boolean;
  zoomed: boolean;
  keyboardOpen: boolean;
  onToggleTouchMode: () => void;
  onToggleKeyboard: () => void;
  onResetZoom: () => void;
  onExitFullscreen: () => void;
}) {
  const [expanded, setExpanded] = useState(false);

  return (
    <div
      className="fixed right-3 z-30 flex items-center gap-1 rounded-full border border-white/15 bg-black/70 p-1 text-xs text-white shadow-lg backdrop-blur-md"
      style={{ top: "calc(0.5rem + env(safe-area-inset-top))" }}
      onPointerDown={(e) => e.stopPropagation()}
    >
      {expanded && (
        <>
          {writeControl && (
            <>
              <button
                type="button"
                onClick={onToggleTouchMode}
                className="inline-flex items-center gap-1 rounded-full px-2.5 py-1 hover:bg-white/15 active:bg-white/25"
              >
                <Icon
                  name={touchMode === "trackpad" ? "location-arrow" : "hand"}
                  className="size-3.5"
                />
                <span>{touchMode === "trackpad" ? "触控板" : "直触"}</span>
              </button>
              <button
                type="button"
                onClick={onToggleKeyboard}
                className={`inline-flex items-center gap-1 rounded-full px-2.5 py-1 ${
                  keyboardOpen ? "bg-blue-600 text-white" : "hover:bg-white/15"
                }`}
              >
                <Icon name="keyboard" className="size-3.5" />
                <span>键盘</span>
              </button>
            </>
          )}
          {zoomed && (
            <button
              type="button"
              onClick={onResetZoom}
              className="inline-flex items-center gap-1 rounded-full px-2.5 py-1 hover:bg-white/15 active:bg-white/25"
            >
              <Icon name="magnifier-minus" className="size-3.5" />
              <span>1×</span>
            </button>
          )}
          <button
            type="button"
            onClick={onExitFullscreen}
            className="inline-flex items-center gap-1 rounded-full px-2.5 py-1 hover:bg-white/15 active:bg-white/25"
          >
            <Icon name="collapse-fullscreen" className="size-3.5" />
            <span>退出全屏</span>
          </button>
        </>
      )}
      <button
        type="button"
        aria-label={expanded ? "收起悬浮控制条" : "展开悬浮控制条"}
        onClick={() => setExpanded((v) => !v)}
        className="inline-flex size-7 items-center justify-center rounded-full hover:bg-white/15 active:bg-white/25"
      >
        <Icon name={expanded ? "xmark" : "sliders"} className="size-3.5" />
      </button>
    </div>
  );
}
