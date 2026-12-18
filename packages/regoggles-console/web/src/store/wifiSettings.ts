const WIFI_KEY = "regoggles.wifiSettings";

export type WifiMode = "ap" | "sta";

export interface WifiChoice {
  mode: WifiMode;
  connected: boolean;
  network: string;
  ssid: string;
}

export const DEFAULT_WIFI: WifiChoice = {
  mode: "sta",
  connected: false,
  network: "",
  ssid: "",
};

function asChoice(row: unknown): WifiChoice {
  if (!row || typeof row !== "object") return DEFAULT_WIFI;
  const body = row as Record<string, unknown>;
  return {
    mode: body.mode === "ap" ? "ap" : "sta",
    connected: body.connected === true,
    network: typeof body.network === "string" ? body.network : "",
    ssid: typeof body.ssid === "string" ? body.ssid : "",
  };
}

export function readWifiSettings(host: string): WifiChoice {
  try {
    const raw = localStorage.getItem(WIFI_KEY);
    if (!raw) return DEFAULT_WIFI;
    const parsed: unknown = JSON.parse(raw);
    if (!parsed || typeof parsed !== "object") return DEFAULT_WIFI;
    return asChoice((parsed as Record<string, unknown>)[host]);
  } catch {
    return DEFAULT_WIFI;
  }
}

export function writeWifiSettings(host: string, choice: WifiChoice) {
  try {
    const raw = localStorage.getItem(WIFI_KEY);
    const parsed: unknown = raw ? JSON.parse(raw) : {};
    const next =
      parsed && typeof parsed === "object" ? { ...(parsed as Record<string, WifiChoice>) } : {};
    next[host] = {
      mode: choice.mode,
      connected: choice.connected,
      network: choice.network,
      ssid: choice.ssid,
    };
    localStorage.setItem(WIFI_KEY, JSON.stringify(next));
  } catch {
    // Keep the choice for this visit.
  }
}
