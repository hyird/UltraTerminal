export type TerminalKeyAction =
  | "copy"
  | "paste-clipboard"
  | "paste-native"
  | "clear"
  | "pass-prevent"
  | "pass";

export interface TerminalKeyEventLike {
  type: string;
  key: string;
  ctrlKey: boolean;
  shiftKey: boolean;
  altKey: boolean;
  metaKey: boolean;
}

export interface TerminalKeyContext {
  isMac: boolean;
  hasSelection: boolean;
}

export function resolveTerminalKeyAction(
  event: TerminalKeyEventLike,
  context: TerminalKeyContext,
): TerminalKeyAction {
  if (event.type !== "keydown") return "pass";

  const key = event.key.toLowerCase();
  const ctrlOnly = event.ctrlKey && !event.altKey && !event.metaKey;
  const metaOnly =
    context.isMac && event.metaKey && !event.ctrlKey && !event.altKey;
  const altOnly = event.altKey && !event.ctrlKey && !event.metaKey;

  if (ctrlOnly && event.shiftKey && key === "c") return "copy";
  if (ctrlOnly && !event.shiftKey && key === "c" && context.hasSelection)
    return "copy";
  if (
    ctrlOnly &&
    !event.shiftKey &&
    event.key === "Insert" &&
    context.hasSelection
  ) {
    return "copy";
  }
  if (metaOnly && !event.shiftKey && key === "c" && context.hasSelection)
    return "copy";

  // Option A (ttyd / Linux / Vim compatible):
  // Ctrl+Shift+V, Shift+Insert, and Cmd+V (macOS) paste; Ctrl+V stays bound to ^V.
  if (ctrlOnly && event.shiftKey && key === "v") return "paste-clipboard";
  if (
    !event.ctrlKey &&
    !event.altKey &&
    !event.metaKey &&
    event.shiftKey &&
    event.key === "Insert"
  ) {
    return "paste-native";
  }
  if (metaOnly && !event.shiftKey && key === "v") return "paste-native";

  if (metaOnly && !event.shiftKey && key === "k") return "clear";

  if (ctrlOnly && !event.shiftKey) {
    if (/^[a-z6/\\[\] ]$/.test(key) || (key === "c" && !context.hasSelection)) {
      return "pass-prevent";
    }
  }
  if (
    ctrlOnly &&
    event.shiftKey &&
    (event.key === "^" || event.key === "_" || event.key === "@")
  ) {
    return "pass-prevent";
  }
  if (altOnly && (event.key === "ArrowLeft" || event.key === "ArrowRight")) {
    return "pass-prevent";
  }

  return "pass";
}

function encodeControlChar(ch: string): string | null {
  const upper = ch.toUpperCase();
  const code = upper.charCodeAt(0);
  if (code >= 65 && code <= 90) {
    return String.fromCharCode(code - 64);
  }
  switch (ch) {
    case "[":
      return "\x1b";
    case "\\":
      return "\x1c";
    case "]":
      return "\x1d";
    case "^":
    case "6":
      return "\x1e";
    case "_":
    case "-":
      return "\x1f";
    case " ":
    case "2":
    case "@":
      return "\x00";
    case "?":
      return "\x7f";
    default:
      return null;
  }
}

export function encodeModifiedTerminalInput(
  data: string,
  ctrl: boolean,
  alt: boolean,
): string {
  if (!data || (!ctrl && !alt)) return data;
  if (ctrl) {
    const first = data[0]!;
    const encoded = encodeControlChar(first);
    if (encoded !== null) {
      return `${alt ? "\x1b" : ""}${encoded}${data.slice(1)}`;
    }
  }
  return alt ? `\x1b${data}` : data;
}

const csiArrowSuffix: Readonly<Record<string, string>> = {
  up: "A",
  down: "B",
  right: "C",
  left: "D",
  home: "H",
  end: "F",
};

const tildeKeyNumber: Readonly<Record<string, string>> = {
  pgup: "5",
  pgdn: "6",
};

const directShortcuts: Readonly<Record<string, string>> = {
  "ctrl-c": "\x03",
  "ctrl-d": "\x04",
  "ctrl-v": "\x16",
  "ctrl-w": "\x17",
  "ctrl-z": "\x1a",
};

export function encodeTerminalAccessoryKey(
  keyId: string,
  ctrl: boolean,
  alt: boolean,
): string {
  if (Object.hasOwn(directShortcuts, keyId)) {
    return directShortcuts[keyId]!;
  }
  if (keyId === "esc") return "\x1b";
  if (keyId === "tab") return alt ? "\x1b\t" : "\t";

  const mod = 1 + (alt ? 2 : 0) + (ctrl ? 4 : 0);
  if (Object.hasOwn(csiArrowSuffix, keyId)) {
    const suffix = csiArrowSuffix[keyId]!;
    return mod === 1 ? `\x1b[${suffix}` : `\x1b[1;${mod}${suffix}`;
  }
  if (Object.hasOwn(tildeKeyNumber, keyId)) {
    const num = tildeKeyNumber[keyId]!;
    return mod === 1 ? `\x1b[${num}~` : `\x1b[${num};${mod}~`;
  }
  return encodeModifiedTerminalInput(keyId, ctrl, alt);
}
