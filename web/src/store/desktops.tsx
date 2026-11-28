import {
  createContext,
  useCallback,
  useContext,
  useEffect,
  useMemo,
  useRef,
  useState,
  type ReactNode,
} from "react";
import { useNavigate } from "react-router";
import type { DesktopTicket } from "../sessions/desktop/desktop.types";
import type { TerminalTicket } from "../sessions/terminal/terminal.types";
import type { Device } from "../pages/devices/device.types";
import {
  closeDesktop,
  openDesktop,
  openTerminal,
} from "../pages/devices/device.service";

export type SessionEntry =
  | {
      kind: "desktop";
      tabKey: string;
      device: Device;
      ticket: DesktopTicket;
      reconnectFailures?: number;
    }
  | {
      kind: "terminal";
      tabKey: string;
      device: Device;
      ticket: TerminalTicket;
      ended?: boolean;
    };

export type DesktopEntry = SessionEntry;

interface DesktopState {
  entries: SessionEntry[];
  active: string;
  connecting: string;
  connect: (
    device: Device,
    approvalId?: string,
    preempt?: boolean,
    verificationCode?: string,
  ) => Promise<void>;
  connectTerminal: (
    device: Device,
    approvalId?: string,
    verificationCode?: string,
  ) => Promise<void>;
  activate: (id: string) => void;
  close: (id: string) => void;
  replace: (id: string, ticket: DesktopTicket, failures: number) => void;
  markTerminalEnded: (id: string) => void;
}
const Context = createContext<DesktopState | null>(null);
export function DesktopProvider({ children }: { children: ReactNode }) {
  const [entries, setEntries] = useState<SessionEntry[]>([]);
  const [active, setActive] = useState("");
  const [connecting, setConnecting] = useState("");
  const mounted = useRef(true);
  const pending = useRef(false);
  const current = useRef(entries);
  current.current = entries;
  const navigate = useNavigate();
  useEffect(() => {
    mounted.current = true;
    return () => {
      mounted.current = false;
    };
  }, []);
  const activate = useCallback(
    (id: string) => {
      setActive(id);
      navigate("/workbench/sessions");
    },
    [navigate],
  );
  const connect = useCallback(
    async (
      device: Device,
      approvalId?: string,
      preempt = false,
      verificationCode?: string,
    ) => {
      const existing = current.current.find(
        (entry) => entry.kind === "desktop" && entry.device.id === device.id,
      );
      if (existing) {
        activate(existing.ticket.id);
        return;
      }
      if (pending.current) return;
      pending.current = true;
      setConnecting(device.id);
      try {
        const ticket = await openDesktop(
          device.id,
          device.writeControl,
          preempt,
          approvalId,
          verificationCode,
        );
        if (!mounted.current) {
          await closeDesktop(ticket.id).catch(() => {});
          return;
        }
        setEntries((items) => [
          ...items,
          { kind: "desktop", tabKey: ticket.id, device, ticket },
        ]);
        activate(ticket.id);
      } finally {
        pending.current = false;
        if (mounted.current) setConnecting("");
      }
    },
    [activate],
  );
  const connectTerminal = useCallback(
    async (device: Device, approvalId?: string, verificationCode?: string) => {
      const existing = current.current.find(
        (entry) =>
          entry.kind === "terminal" &&
          entry.device.id === device.id &&
          !entry.ended,
      );
      if (existing) {
        activate(existing.ticket.id);
        return;
      }
      if (pending.current) return;
      pending.current = true;
      setConnecting(device.id);
      try {
        const ticket = await openTerminal(
          device.id,
          approvalId,
          verificationCode,
        );
        if (!mounted.current) {
          await closeDesktop(ticket.id).catch(() => {});
          return;
        }
        setEntries((items) => [
          ...items.filter(
            (entry) =>
              !(
                entry.kind === "terminal" &&
                entry.device.id === device.id &&
                entry.ended
              ),
          ),
          { kind: "terminal", tabKey: ticket.id, device, ticket },
        ]);
        activate(ticket.id);
      } finally {
        pending.current = false;
        if (mounted.current) setConnecting("");
      }
    },
    [activate],
  );
  const close = useCallback(
    (id: string) => {
      setEntries((items) => {
        const remaining = items.filter((entry) => entry.ticket.id !== id);
        current.current = remaining;
        return remaining;
      });
      setActive((selected) => {
        if (selected !== id) return selected;
        const next = current.current[0]?.ticket.id ?? "";
        if (!next) queueMicrotask(() => navigate("/workbench/devices"));
        return next;
      });
    },
    [navigate],
  );
  const replace = useCallback(
    (id: string, ticket: DesktopTicket, failures: number) => {
      setEntries((items) =>
        items.map((entry) =>
          entry.kind === "desktop" && entry.ticket.id === id
            ? { ...entry, ticket, reconnectFailures: failures }
            : entry,
        ),
      );
      setActive((selected) => (selected === id ? ticket.id : selected));
    },
    [],
  );
  const markTerminalEnded = useCallback((id: string) => {
    setEntries((items) =>
      items.map((entry) =>
        entry.kind === "terminal" && entry.ticket.id === id && !entry.ended
          ? { ...entry, ended: true }
          : entry,
      ),
    );
  }, []);
  const value = useMemo(
    () => ({
      entries,
      active,
      connecting,
      connect,
      connectTerminal,
      activate,
      close,
      replace,
      markTerminalEnded,
    }),
    [
      entries,
      active,
      connecting,
      connect,
      connectTerminal,
      activate,
      close,
      replace,
      markTerminalEnded,
    ],
  );
  return <Context.Provider value={value}>{children}</Context.Provider>;
}
export function useDesktops() {
  const state = useContext(Context);
  if (!state) throw new Error("Desktop context missing");
  return state;
}
