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
