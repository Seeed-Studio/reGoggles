import { create } from "zustand";
import { logoutDevice, setPassword, verifyDeviceLogin } from "../client/device";
import { DeviceHttpError } from "../client/http";
import {
  authSessions,
  clearHostAuth,
  clearHostPassword,
  isHostAuthed,
  setHostAuth,
  setHostPassword,
  subscribeAuth,
  type DeviceCreds,
} from "../client/session";
import { useBoardStore } from "./useBoardStore";

export type LoginError = "empty" | "denied" | "unreachable" | "mismatch" | "short" | "same";

/** Firmware image default for root. Login with this goes to the change-password step. */
export const FACTORY_PASSWORD = "regoggles";

function isFactoryPassword(password: string): boolean {
  return password === FACTORY_PASSWORD;
}

interface DeviceAuthState {
  sessions: Record<string, DeviceCreds>;
  busy: boolean;
  error: LoginError | null;
  mustChange: boolean;
  isAuthed: (host: string) => boolean;
  login: (host: string, username: string, password: string) => Promise<boolean>;
  finishFirstPassword: (
    host: string,
    nextPassword: string,
    again: string,
  ) => Promise<boolean>;
  logout: (host: string) => void;
  clearError: () => void;
}

let factoryPassword = "";

export const useDeviceAuthStore = create<DeviceAuthState>((set, get) => {
  subscribeAuth(() => set({ sessions: authSessions() }));
  return {
    sessions: authSessions(),
    busy: false,
    error: null,
    mustChange: false,
    isAuthed: (host) => isHostAuthed(host),
    login: async (host, username, password) => {
      const user = username.trim();
      if (!user || !password) {
        set({ error: "empty", busy: false });
        return false;
      }
      set({ busy: true, error: null });
      try {
        const session = await verifyDeviceLogin(host, user, password);
        setHostAuth(host, user, session.token);
        setHostPassword(host, password);
        if (session.mustChangePassword || isFactoryPassword(password)) {
          factoryPassword = password;
          set({ busy: false, error: null, mustChange: true, sessions: authSessions() });
          return false;
        }
        factoryPassword = "";
        set({ busy: false, error: null, mustChange: false, sessions: authSessions() });
        await useBoardStore.getState().refresh().catch(() => undefined);
        await useBoardStore.getState().refreshDevices().catch(() => undefined);
        return true;
      } catch (error) {
        const denied =
          error instanceof DeviceHttpError &&
          (error.code === "unauthorized" ||
            error.code === "mustChange" ||
            error.detail === "unauthorized");
        set({
          busy: false,
          mustChange: false,
          error:
            denied
              ? "denied"
              : error instanceof DeviceHttpError && error.code === "unreachable"
                ? "unreachable"
                : "denied",
        });
        return false;
      }
    },
    finishFirstPassword: async (host, nextPassword, again) => {
      if (nextPassword.length < 6) {
        set({ error: "short" });
        return false;
      }
      if (nextPassword !== again) {
        set({ error: "mismatch" });
        return false;
      }
      if (nextPassword === factoryPassword || isFactoryPassword(nextPassword)) {
        set({ error: "same" });
        return false;
      }
      const user = get().sessions[host]?.username || "root";
      const oldPassword = factoryPassword || FACTORY_PASSWORD;
      set({ busy: true, error: null });
      try {
        await setPassword(host, oldPassword, nextPassword, user);
        setHostPassword(host, nextPassword);
        factoryPassword = "";
        set({ busy: false, mustChange: false, error: null });
        await useBoardStore.getState().refresh().catch(() => undefined);
        await useBoardStore.getState().refreshDevices().catch(() => undefined);
        return true;
      } catch (error) {
        set({
          busy: false,
          error:
            error instanceof DeviceHttpError && error.code === "unreachable"
              ? "unreachable"
              : "denied",
        });
        return false;
      }
    },
    logout: (host) => {
      void logoutDevice(host).catch(() => undefined);
      clearHostAuth(host);
      clearHostPassword(host);
      useBoardStore.getState().clearFacts();
      factoryPassword = "";
      set({ sessions: authSessions(), error: null, busy: false, mustChange: false });
    },
    clearError: () => set({ error: null }),
  };
});
