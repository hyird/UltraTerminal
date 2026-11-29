import { expect, test } from "bun:test";
import {
  encodeModifiedTerminalInput,
  encodeTerminalAccessoryKey,
  resolveTerminalKeyAction,
} from "../../web/src/sessions/terminal/terminal_input.protocol";

function keyEvent(
  key: string,
  mods: {
    type?: string;
    ctrlKey?: boolean;
    shiftKey?: boolean;
    altKey?: boolean;
    metaKey?: boolean;
  } = {},
) {
  return {
    type: mods.type ?? "keydown",
    key,
    ctrlKey: mods.ctrlKey ?? false,
    shiftKey: mods.shiftKey ?? false,
    altKey: mods.altKey ?? false,
    metaKey: mods.metaKey ?? false,
  };
}

test("resolveTerminalKeyAction implements Option A with full Vim and browser-conflict compatibility", () => {
  // Ctrl+V must pass through to terminal (Vim visual block mode ^V).
  expect(
    resolveTerminalKeyAction(keyEvent("v", { ctrlKey: true }), {
      isMac: false,
      hasSelection: false,
    }),
  ).toBe("pass-prevent");

  // Paste uses Ctrl+Shift+V, Shift+Insert, or Cmd+V on macOS.
  expect(
    resolveTerminalKeyAction(keyEvent("V", { ctrlKey: true, shiftKey: true }), {
      isMac: false,
      hasSelection: false,
    }),
  ).toBe("paste-clipboard");
  expect(
    resolveTerminalKeyAction(keyEvent("Insert", { shiftKey: true }), {
      isMac: false,
      hasSelection: false,
    }),
  ).toBe("paste-native");
  expect(
    resolveTerminalKeyAction(keyEvent("v", { metaKey: true }), {
      isMac: true,
      hasSelection: false,
    }),
  ).toBe("paste-native");

  // Ctrl+C copies when selected, sends ^C when unselected.
  expect(
    resolveTerminalKeyAction(keyEvent("c", { ctrlKey: true }), {
      isMac: false,
      hasSelection: true,
    }),
  ).toBe("copy");
  expect(
    resolveTerminalKeyAction(keyEvent("c", { ctrlKey: true }), {
      isMac: false,
      hasSelection: false,
    }),
  ).toBe("pass-prevent");
  expect(
    resolveTerminalKeyAction(keyEvent("C", { ctrlKey: true, shiftKey: true }), {
      isMac: false,
      hasSelection: false,
    }),
  ).toBe("copy");

  // macOS Cmd+C / Cmd+K.
  expect(
    resolveTerminalKeyAction(keyEvent("c", { metaKey: true }), {
      isMac: true,
      hasSelection: true,
    }),
  ).toBe("copy");
  expect(
    resolveTerminalKeyAction(keyEvent("k", { metaKey: true }), {
      isMac: true,
      hasSelection: false,
    }),
  ).toBe("clear");

  // Vim / Tmux / Readline hotkeys prevent browser defaults.
  for (const key of [
    "w",
    "f",
    "b",
    "d",
    "u",
    "r",
    "o",
    "g",
    "p",
    "n",
    "h",
    "j",
    "k",
    "l",
    "[",
    "]",
    "\\",
  ]) {
    expect(
      resolveTerminalKeyAction(keyEvent(key, { ctrlKey: true }), {
        isMac: false,
        hasSelection: false,
      }),
    ).toBe("pass-prevent");
  }
  expect(
    resolveTerminalKeyAction(keyEvent("^", { ctrlKey: true, shiftKey: true }), {
      isMac: false,
      hasSelection: false,
    }),
  ).toBe("pass-prevent");
  expect(
    resolveTerminalKeyAction(keyEvent("ArrowLeft", { altKey: true }), {
      isMac: false,
      hasSelection: false,
    }),
  ).toBe("pass-prevent");
});

test("encodeModifiedTerminalInput and encodeTerminalAccessoryKey emit valid VT sequences", () => {
  expect(encodeModifiedTerminalInput("c", true, false)).toBe("\x03");
  expect(encodeModifiedTerminalInput("v", true, false)).toBe("\x16");
  expect(encodeModifiedTerminalInput("w", true, false)).toBe("\x17");
  expect(encodeModifiedTerminalInput("[", true, false)).toBe("\x1b");
  expect(encodeModifiedTerminalInput("b", false, true)).toBe("\x1bb");
  expect(encodeModifiedTerminalInput("d", true, true)).toBe("\x1b\x04");

  expect(encodeTerminalAccessoryKey("esc", false, false)).toBe("\x1b");
  expect(encodeTerminalAccessoryKey("tab", false, false)).toBe("\t");
  expect(encodeTerminalAccessoryKey("up", false, false)).toBe("\x1b[A");
  expect(encodeTerminalAccessoryKey("up", true, false)).toBe("\x1b[1;5A");
  expect(encodeTerminalAccessoryKey("left", false, true)).toBe("\x1b[1;3D");
  expect(encodeTerminalAccessoryKey("pgdn", true, false)).toBe("\x1b[6;5~");
  expect(encodeTerminalAccessoryKey("ctrl-v", false, false)).toBe("\x16");
  expect(encodeTerminalAccessoryKey(":", false, false)).toBe(":");
});
