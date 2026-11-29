export async function copyTerminalText(text: string): Promise<boolean> {
  if (!text) return false;
  try {
    if (globalThis.navigator?.clipboard?.writeText) {
      await globalThis.navigator.clipboard.writeText(text);
      return true;
    }
  } catch {
    // Fall back to execCommand when clipboard API is unavailable (e.g. plain HTTP).
  }
  if (typeof document === "undefined") return false;
  const textarea = document.createElement("textarea");
  textarea.value = text;
  textarea.setAttribute("readonly", "");
  textarea.style.position = "fixed";
  textarea.style.left = "-9999px";
  textarea.style.top = "0";
  textarea.style.opacity = "0";
  document.body.appendChild(textarea);
  try {
    textarea.select();
    textarea.setSelectionRange(0, text.length);
    return document.execCommand("copy");
  } catch {
    return false;
  } finally {
    textarea.remove();
  }
}

export async function readTerminalText(): Promise<string | null> {
  try {
    if (globalThis.navigator?.clipboard?.readText) {
      return await globalThis.navigator.clipboard.readText();
    }
  } catch {
    // Return null so callers can prompt native paste fallback.
  }
  return null;
}
