import {
  createContext,
  useCallback,
  useContext,
  useEffect,
  useMemo,
  useReducer,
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
import { useDevices } from "./devices";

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

interface SessionReducerState {
  entries: SessionEntry[];
  active: string;
}

type SessionAction =
  | { type: "activate"; id: string }
  | { type: "add-desktop"; device: Device; ticket: DesktopTicket }
  | { type: "add-terminal"; device: Device; ticket: TerminalTicket }
  | { type: "close"; id: string }
  | { type: "replace"; id: string; ticket: DesktopTicket; failures: number }
  | { type: "mark-terminal-ended"; id: string };

function sessionReducer(
  state: SessionReducerState,
  action: SessionAction,
): SessionReducerState {
  switch (action.type) {
    case "activate":
      return state.active === action.id
        ? state
        : { ...state, active: action.id };
    case "add-desktop":
      return {
        entries: [
          ...state.entries,
          {
            kind: "desktop",
            tabKey: action.ticket.id,
            device: action.device,
            ticket: action.ticket,
          },
        ],
        active: action.ticket.id,
      };
    case "add-terminal":
      return {
        entries: [
          ...state.entries.filter(
            (entry) =>
              !(
                entry.kind === "terminal" &&
                entry.device.id === action.device.id &&
                entry.ended
              ),
          ),
          {
            kind: "terminal",
            tabKey: action.ticket.id,
            device: action.device,
            ticket: action.ticket,
          },
        ],
        active: action.ticket.id,
      };
    case "close": {
      const remaining = state.entries.filter(
        (entry) => entry.ticket.id !== action.id,
      );
      const nextActive =
        state.active === action.id
          ? (remaining[0]?.ticket.id ?? "")
          : state.active;
      return { entries: remaining, active: nextActive };
    }
    case "replace":
      return {
        entries: state.entries.map((entry) =>
          entry.kind === "desktop" && entry.ticket.id === action.id
            ? {
                ...entry,
                ticket: action.ticket,
                reconnectFailures: action.failures,
              }
            : entry,
        ),
        active: state.active === action.id ? action.ticket.id : state.active,
      };
    case "mark-terminal-ended":
      return {
        ...state,
        entries: state.entries.map((entry) =>
          entry.kind === "terminal" &&
          entry.ticket.id === action.id &&
          !entry.ended
            ? { ...entry, ended: true }
            : entry,
        ),
      };
  }
}

const Context = createContext<DesktopState | null>(null);
export function DesktopProvider({ children }: { children: ReactNode }) {
  const { devices } = useDevices();
  const [state, dispatch] = useReducer(sessionReducer, {
    entries: [],
    active: "",
  });
  const [connecting, setConnecting] = useState("");
  const mounted = useRef(true);
  const pending = useRef(false);
  const entries = useMemo(() => {
    if (state.entries.length === 0 || devices.length === 0) {
      return state.entries;
    }
    const byId = new Map(devices.map((device) => [device.id, device]));
    return state.entries.map((entry) => {
      const fresh = byId.get(entry.device.id);
      if (!fresh || fresh === entry.device) return entry;
      // Preserve explicit writeControl granted by an approval ticket if different.
      const merged =
        fresh.writeControl === entry.device.writeControl
          ? fresh
          : { ...fresh, writeControl: entry.device.writeControl };
      return { ...entry, device: merged };
    });
  }, [state.entries, devices]);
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
      dispatch({ type: "activate", id });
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
        dispatch({ type: "add-desktop", device, ticket });
        navigate("/workbench/sessions");
      } finally {
        pending.current = false;
        if (mounted.current) setConnecting("");
      }
    },
    [activate, navigate],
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
        dispatch({ type: "add-terminal", device, ticket });
        navigate("/workbench/sessions");
      } finally {
        pending.current = false;
        if (mounted.current) setConnecting("");
      }
    },
    [activate, navigate],
  );
  const close = useCallback((id: string) => {
    dispatch({ type: "close", id });
  }, []);
  const replace = useCallback(
    (id: string, ticket: DesktopTicket, failures: number) => {
      dispatch({ type: "replace", id, ticket, failures });
    },
    [],
  );
  const markTerminalEnded = useCallback((id: string) => {
    dispatch({ type: "mark-terminal-ended", id });
  }, []);
  const value = useMemo(
    () => ({
      entries,
      active: state.active,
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
      state.active,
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
