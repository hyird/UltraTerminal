import {
  createContext,
  useCallback,
  useContext,
  useEffect,
  useMemo,
  useState,
  type ReactNode,
} from "react";
import { observeDevices } from "../pages/devices/device.service";
import type { Device } from "../pages/devices/device.types";
import type { Approval, TelegramInfo } from "../pages/identity/identity.types";
import { useAuth } from "./auth";

export interface DevicesState {
  devices: Device[];
  loading: boolean;
  error: string;
  reconnect: () => void;
}

const DevicesContext = createContext<DevicesState | null>(null);
const ApprovalsContext = createContext<Approval[] | null>(null);
const TelegramContext = createContext<TelegramInfo | null | undefined>(
  undefined,
);

export function DeviceProvider({ children }: { children: ReactNode }) {
  const { user } = useAuth();
  const scope = user?.role === "admin" ? "administration" : "personal";
  const [devices, setDevices] = useState<Device[]>([]);
  const [approvals, setApprovals] = useState<Approval[]>([]);
  const [telegram, setTelegram] = useState<TelegramInfo | null>(null);
  const [loading, setLoading] = useState(true);
  const [error, setError] = useState("");
  const [attempt, setAttempt] = useState(0);

  const reconnect = useCallback(() => {
    setAttempt((value) => value + 1);
  }, []);

  useEffect(() => {
    setLoading(true);
    setError("");
    setDevices([]);
    return observeDevices(
      (items) => {
        setDevices(items);
        setLoading(false);
        setError("");
      },
      (item) =>
        setDevices((items) => {
          const found = items.some((entry) => entry.id === item.id);
          return found
            ? items.map((entry) => (entry.id === item.id ? item : entry))
            : [...items, item];
        }),
      (id) => setDevices((items) => items.filter((entry) => entry.id !== id)),
      setApprovals,
      (message) => {
        setLoading(false);
        setError(message);
      },
      scope,
      setTelegram,
    );
  }, [scope, attempt]);

  const devicesValue = useMemo(
    () => ({ devices, loading, error, reconnect }),
    [devices, loading, error, reconnect],
  );

  return (
    <DevicesContext.Provider value={devicesValue}>
      <ApprovalsContext.Provider value={approvals}>
        <TelegramContext.Provider value={telegram}>
          {children}
        </TelegramContext.Provider>
      </ApprovalsContext.Provider>
    </DevicesContext.Provider>
  );
}

export function useDevices(): DevicesState {
  const state = useContext(DevicesContext);
  if (!state) throw new Error("Device state missing");
  return state;
}

export function useApprovals(): Approval[] {
  const approvals = useContext(ApprovalsContext);
  if (!approvals) throw new Error("Approvals state missing");
  return approvals;
}

export function useTelegram(): TelegramInfo | null {
  const telegram = useContext(TelegramContext);
  if (telegram === undefined) throw new Error("Telegram state missing");
  return telegram;
}
