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
import type { User } from "../modules/identity/identity.types";
import { currentUser, logout } from "../modules/identity/identity.service";
import { authEvents } from "../lib/http";
interface Auth {
  user: User | null;
  loading: boolean;
  error: string;
  accept: (user: User) => void;
  signOut: () => Promise<void>;
  refresh: () => Promise<void>;
}
const Context = createContext<Auth | null>(null);
export function AuthProvider({ children }: { children: ReactNode }) {
  const [user, setUser] = useState<User | null>(null);
  const [loading, setLoading] = useState(true);
  const [error, setError] = useState("");
  const mounted = useRef(true);
  const requestSeq = useRef(0);
  const accept = useCallback((next: User) => {
    requestSeq.current++;
    setUser(next);
    setError("");
    setLoading(false);
  }, []);
  const refresh = useCallback(async () => {
    const seq = ++requestSeq.current;
    setLoading(true);
    setError("");
    try {
      const value = await currentUser();
      if (mounted.current && seq === requestSeq.current) {
        setUser(value);
      }
    } catch {
      if (mounted.current && seq === requestSeq.current) {
        setError("无法连接平台，请检查网络后重试");
      }
    } finally {
      if (mounted.current && seq === requestSeq.current) {
        setLoading(false);
      }
    }
  }, []);
  useEffect(() => {
    mounted.current = true;
    const seq = ++requestSeq.current;
    currentUser()
      .then((value) => {
        if (mounted.current && seq === requestSeq.current) setUser(value);
      })
      .catch(() => {
        if (mounted.current && seq === requestSeq.current)
          setError("无法连接平台，请检查网络后重试");
      })
      .finally(() => {
        if (mounted.current && seq === requestSeq.current) setLoading(false);
      });
    const expired = () => {
      requestSeq.current++;
      if (!mounted.current) return;
      setUser(null);
      setLoading(false);
    };
    authEvents.addEventListener("expired", expired);
    return () => {
      mounted.current = false;
      requestSeq.current++;
      authEvents.removeEventListener("expired", expired);
    };
  }, []);
  const signOut = useCallback(async () => {
    requestSeq.current++;
    await logout();
    if (mounted.current) {
      setUser(null);
      setLoading(false);
    }
  }, []);
  const value = useMemo(
    () => ({ user, loading, error, accept, signOut, refresh }),
    [user, loading, error, accept, signOut, refresh],
  );
  return <Context.Provider value={value}>{children}</Context.Provider>;
}
export function useAuth() {
  const context = useContext(Context);
  if (!context) throw new Error("Authentication context missing");
  return context;
}
