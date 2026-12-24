export type TerminalStatus =
  "connecting" | "connected" | "exited" | "disconnected";

export interface TerminalCallbacks {
  onStatus: (status: TerminalStatus, detail?: string) => void;
  onData: (bytes: Uint8Array) => void;
  onExit: (exitCode: number) => void;
  onError: (message: string) => void;
}
