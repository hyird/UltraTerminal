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
import type {
  DesktopTicket,
  SessionAuthorization,
  TerminalTicket,
} from "../modules/sessions/session.types";
import type { Device } from "../modules/devices/device.types";
import {
  closeSession,
  openDesktopSession,
  openTerminalSession,
} from "../modules/sessions/session.service";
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

interface ConnectOptions extends SessionAuthorization {
  preempt?: boolean;
}

interface SessionState {
  entries: SessionEntry[];
  active: string;
  connecting: string;
  connect: (
    device: Device,
    kind: SessionEntry["kind"],
    options?: ConnectOptions,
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

const Context = createContext<SessionState | null>(null);
export function SessionProvider({ children }: { children: ReactNode }) {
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
      kind: SessionEntry["kind"],
      options: ConnectOptions = {},
    ) => {
      const existing = current.current.find(
        (entry) =>
          entry.kind === kind &&
          entry.device.id === device.id &&
          (entry.kind !== "terminal" || !entry.ended),
      );
      if (existing) {
        activate(existing.ticket.id);
        return;
      }
      if (pending.current) return;
      if (
        kind === "desktop"
          ? !device.captureAvailable
          : !device.terminalAvailable
      )
        throw new Error("设备当前不支持此连接方式");
      pending.current = true;
      setConnecting(device.id);
      try {
        const action: SessionAction =
          kind === "desktop"
            ? {
                type: "add-desktop",
                device,
                ticket: await openDesktopSession(device.id, {
                  ...options,
                  writeControl: device.writeControl,
                  preempt: options.preempt ?? false,
                }),
              }
            : {
                type: "add-terminal",
                device,
                ticket: await openTerminalSession(device.id, options),
              };
        if (!mounted.current) {
          await closeSession(action.ticket.id).catch(() => {});
          return;
        }
        dispatch(action);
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
      activate,
      close,
      replace,
      markTerminalEnded,
    ],
  );
  return <Context.Provider value={value}>{children}</Context.Provider>;
}
export function useSessions() {
  const state = useContext(Context);
  if (!state) throw new Error("Session context missing");
  return state;
}
