// Physical browser key codes mapped to the Windows virtual keys in session.proto.
const keys: Readonly<Record<string, number>> = {
  Backspace: 0x08,
  Tab: 0x09,
  Enter: 0x0d,
  NumpadEnter: 0x10d,
  Pause: 0x13,
  CapsLock: 0x14,
  Escape: 0x1b,
  Space: 0x20,
  PageUp: 0x21,
  PageDown: 0x22,
  End: 0x23,
  Home: 0x24,
  ArrowLeft: 0x25,
  ArrowUp: 0x26,
  ArrowRight: 0x27,
  ArrowDown: 0x28,
  PrintScreen: 0x2c,
  Insert: 0x2d,
  Delete: 0x2e,
  MetaLeft: 0x5b,
  MetaRight: 0x5c,
  ContextMenu: 0x5d,
  NumpadMultiply: 0x6a,
  NumpadAdd: 0x6b,
  NumpadSubtract: 0x6d,
  NumpadDecimal: 0x6e,
  NumpadDivide: 0x6f,
  NumLock: 0x90,
  ScrollLock: 0x91,
  ShiftLeft: 0xa0,
  ShiftRight: 0xa1,
  ControlLeft: 0xa2,
  ControlRight: 0xa3,
  AltLeft: 0xa4,
  AltRight: 0xa5,
  Semicolon: 0xba,
  Equal: 0xbb,
  Comma: 0xbc,
  Minus: 0xbd,
  Period: 0xbe,
  Slash: 0xbf,
  Backquote: 0xc0,
  BracketLeft: 0xdb,
  Backslash: 0xdc,
  BracketRight: 0xdd,
  Quote: 0xde,
  IntlBackslash: 0xe2,
};
export function virtualKey(code: string): number | undefined {
  if (/^Key[A-Z]$/.test(code)) return code.charCodeAt(3);
  if (/^Digit[0-9]$/.test(code)) return code.charCodeAt(5);
  if (/^Numpad[0-9]$/.test(code)) return 0x60 + Number(code.at(-1));
  if (/^F([1-9]|1[0-9]|2[0-4])$/.test(code))
    return 0x6f + Number(code.slice(1));
  return Object.hasOwn(keys, code) ? keys[code] : undefined;
}

const asciiMap: Readonly<Record<string, { code: number; shift: boolean }>> = {
  " ": { code: 0x20, shift: false },
  "\n": { code: 0x0d, shift: false },
  "\r": { code: 0x0d, shift: false },
  "\t": { code: 0x09, shift: false },
  "!": { code: 0x31, shift: true },
  "@": { code: 0x32, shift: true },
  "#": { code: 0x33, shift: true },
  $: { code: 0x34, shift: true },
  "%": { code: 0x35, shift: true },
  "^": { code: 0x36, shift: true },
  "&": { code: 0x37, shift: true },
  "*": { code: 0x38, shift: true },
  "(": { code: 0x39, shift: true },
  ")": { code: 0x30, shift: true },
  ";": { code: 0xba, shift: false },
  ":": { code: 0xba, shift: true },
  "=": { code: 0xbb, shift: false },
  "+": { code: 0xbb, shift: true },
  ",": { code: 0xbc, shift: false },
  "<": { code: 0xbc, shift: true },
  "-": { code: 0xbd, shift: false },
  _: { code: 0xbd, shift: true },
  ".": { code: 0xbe, shift: false },
  ">": { code: 0xbe, shift: true },
  "/": { code: 0xbf, shift: false },
  "?": { code: 0xbf, shift: true },
  "`": { code: 0xc0, shift: false },
  "~": { code: 0xc0, shift: true },
  "[": { code: 0xdb, shift: false },
  "{": { code: 0xdb, shift: true },
  "\\": { code: 0xdc, shift: false },
  "|": { code: 0xdc, shift: true },
  "]": { code: 0xdd, shift: false },
  "}": { code: 0xdd, shift: true },
  "'": { code: 0xde, shift: false },
  '"': { code: 0xde, shift: true },
};

export function asciiKeyStroke(
  char: string,
): { code: number; shift: boolean } | null {
  if (char.length !== 1) return null;
  const cp = char.charCodeAt(0);
  if (cp >= 0x61 && cp <= 0x7a) return { code: cp - 32, shift: false };
  if (cp >= 0x41 && cp <= 0x5a) return { code: cp, shift: true };
  if (cp >= 0x30 && cp <= 0x39) return { code: cp, shift: false };
  return Object.hasOwn(asciiMap, char) ? (asciiMap[char] ?? null) : null;
}

const utf8Encoder = new TextEncoder();

export function chunkUtf8Text(text: string, maxBytes = 512): string[] {
  const sanitized = text.replaceAll("\0", "");
  if (!sanitized) return [];
  const limit = Math.max(4, maxBytes);
  const chunks: string[] = [];
  let current = "";
  let currentBytes = 0;
  for (const ch of sanitized) {
    const size = utf8Encoder.encode(ch).length;
    if (currentBytes + size > limit && current) {
      chunks.push(current);
      current = ch;
      currentBytes = size;
    } else {
      current += ch;
      currentBytes += size;
    }
  }
  if (current) chunks.push(current);
  return chunks;
}

export interface DesktopImeInputEvent {
  isComposing?: boolean;
  inputType?: string;
}

export interface DesktopImeKeyEvent {
  key: string;
  isComposing?: boolean;
  preventDefault?: () => void;
}

export interface DesktopImeProxyOptions {
  readValue: () => string;
  writeValue: (value: string) => void;
  onText: (text: string) => void;
  onTapKey: (codeName: string) => void;
  scheduleTask?: (callback: () => void) => ReturnType<typeof setTimeout>;
  cancelTask?: (handle: ReturnType<typeof setTimeout>) => void;
}

type SuppressedTextareaKey = "Enter" | "Tab" | "Backspace";

function commonPrefixLength(a: string, b: string): number {
  const limit = Math.min(a.length, b.length);
  let i = 0;
  while (i < limit && a.charCodeAt(i) === b.charCodeAt(i)) i++;
  return i;
}

// Reconciles compositionend + input ordering differences across mobile/desktop IMEs
// and suppresses duplicate Enter/Tab/Backspace events without mutating textarea.value mid-composition.
export class DesktopImeProxy {
  private composing = false;
  private flushedValue = "";
  private pendingComposition = false;
  private pendingCompositionData = "";
  private suppressedKey: SuppressedTextareaKey | null = null;
  private flushTimer: ReturnType<typeof setTimeout> | undefined;
  private readonly scheduleTask: (
    callback: () => void,
  ) => ReturnType<typeof setTimeout>;
  private readonly cancelTask: (handle: ReturnType<typeof setTimeout>) => void;

  constructor(private readonly options: DesktopImeProxyOptions) {
    this.scheduleTask =
      options.scheduleTask ??
      ((callback) => globalThis.setTimeout(callback, 0));
    this.cancelTask =
      options.cancelTask ?? ((handle) => globalThis.clearTimeout(handle));
  }

  handleCompositionStart(): void {
    this.clearTimer();
    if (this.pendingComposition) {
      const added = this.consumeUnflushedText(this.options.readValue(), true);
      if (added) this.options.onText(added);
    } else {
      this.flushedValue = this.options.readValue();
    }
    this.suppressedKey = null;
    this.composing = true;
  }

  handleCompositionEnd(data = ""): void {
    this.composing = false;
    this.pendingComposition = true;
    this.pendingCompositionData = data;
    this.scheduleFlushAndClear();
  }

  handleInput(event: DesktopImeInputEvent = {}): void {
    if (this.composing || event.isComposing) return;
    const value = this.options.readValue();
    const prefixLen = commonPrefixLength(this.flushedValue, value);
    const added = value.slice(prefixLen);

    if (this.suppressedKey === "Enter") {
      if (
        event.inputType === "insertLineBreak" ||
        added === "\n" ||
        added === "\r\n" ||
        added === "\r"
      ) {
        this.suppressedKey = null;
        this.flushedValue = value;
        this.pendingComposition = false;
        this.pendingCompositionData = "";
        this.scheduleFlushAndClear();
        return;
      }
    } else if (this.suppressedKey === "Tab") {
      if (added === "\t") {
        this.suppressedKey = null;
        this.flushedValue = value;
        this.pendingComposition = false;
        this.pendingCompositionData = "";
        this.scheduleFlushAndClear();
        return;
      }
    } else if (this.suppressedKey === "Backspace") {
      if (
        event.inputType?.startsWith("delete") ||
        (value.length < this.flushedValue.length && prefixLen === value.length)
      ) {
        this.suppressedKey = null;
        this.flushedValue = value;
        this.pendingComposition = false;
        this.pendingCompositionData = "";
        this.scheduleFlushAndClear();
        return;
      }
    }
    this.suppressedKey = null;

    if (value.length < this.flushedValue.length && prefixLen === value.length) {
      this.flushedValue = value;
      this.pendingComposition = false;
      this.pendingCompositionData = "";
      this.scheduleFlushAndClear();
      return;
    }

    const text = this.consumeUnflushedText(value, false);
    if (text) this.options.onText(text);
    this.scheduleFlushAndClear();
  }

  handleKeyDown(event: DesktopImeKeyEvent): boolean {
    if (this.composing || event.isComposing) return false;
    if (
      event.key === "Backspace" ||
      event.key === "Enter" ||
      event.key === "Tab" ||
      event.key === "Escape" ||
      event.key === "Delete" ||
      event.key.startsWith("Arrow")
    ) {
      event.preventDefault?.();
      this.suppressedKey =
        event.key === "Enter" ||
        event.key === "Tab" ||
        event.key === "Backspace"
          ? event.key
          : null;
      if (this.suppressedKey) this.scheduleFlushAndClear();
      this.options.onTapKey(event.key);
      return true;
    }
    return false;
  }

  flushAndClear(): void {
    this.clearTimer();
    if (this.composing) return;
    const value = this.options.readValue();
    const text = this.consumeUnflushedText(value, true);
    if (text) this.options.onText(text);
    if (this.options.readValue() === value && value !== "") {
      this.options.writeValue("");
    }
    this.flushedValue = "";
    this.suppressedKey = null;
  }

  reset(): void {
    this.clearTimer();
    this.composing = false;
    this.flushedValue = "";
    this.pendingComposition = false;
    this.pendingCompositionData = "";
    this.suppressedKey = null;
    if (this.options.readValue() !== "") {
      this.options.writeValue("");
    }
  }

  private consumeUnflushedText(
    value: string,
    allowCompositionDataFallback: boolean,
  ): string {
    const prefixLen = commonPrefixLength(this.flushedValue, value);
    let added = value.slice(prefixLen);
    if (
      !added &&
      allowCompositionDataFallback &&
      this.pendingComposition &&
      this.pendingCompositionData &&
      this.flushedValue === "" &&
      value === ""
    ) {
      added = this.pendingCompositionData;
    }
    this.flushedValue = value;
    this.pendingComposition = false;
    this.pendingCompositionData = "";
    return added;
  }

  private scheduleFlushAndClear(): void {
    this.clearTimer();
    this.flushTimer = this.scheduleTask(() => {
      this.flushTimer = undefined;
      this.flushAndClear();
    });
  }

  private clearTimer(): void {
    if (this.flushTimer !== undefined) {
      this.cancelTask(this.flushTimer);
      this.flushTimer = undefined;
    }
  }
}
