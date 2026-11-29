import { expect, test } from "bun:test";
import { resolveTerminalKeyAction } from "../../web/src/sessions/terminal/terminal_input.protocol";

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
