import type { DeviceFacts } from "../client/device";
import { linkKindOf } from "./board";

export function formatBytes(bytes: number): string {
  if (bytes < 1024) return `${bytes} B`;
  const units = ["KB", "MB", "GB", "TB"];
  let value = bytes / 1024;
  let unit = 0;
  while (value >= 1024 && unit < units.length - 1) {
    value /= 1024;
    unit += 1;
  }
  const digits = value >= 10 || Number.isInteger(value) ? 0 : 1;
  return `${value.toFixed(digits)} ${units[unit]}`;
}

export function storageShare(used: number | null, total: number | null): number | null {
  if (used == null || total == null || total <= 0) return null;
  return Math.max(0, Math.min(100, (used / total) * 100));
}

/** Ring fill. Tiny usage still paints a sliver so 81 MB / 54 GB is not an empty circle. */
export function ringFill(percent: number | null): number {
  if (percent == null || percent <= 0) return 0;
  return Math.max(3, Math.min(100, percent));
}

export function percentLabel(percent: number | null, dash = "—"): string {
  if (percent == null) return dash;
  if (percent <= 0) return "0%";
  if (percent < 1) return `${percent.toFixed(2)}%`;
  return `${Math.round(percent)}%`;
}

export function upgradeGate(facts: {
  storageUsed: number | null;
  storageTotal: number | null;
} | null): "unknown" | "storage" | "ready" {
  if (!facts || facts.storageUsed == null || facts.storageTotal == null || facts.storageTotal <= 0) {
    return "unknown";
  }
  const free = (facts.storageTotal - facts.storageUsed) / facts.storageTotal;
  if (free < 0.1) return "storage";
  return "ready";
}

export function macText(facts: DeviceFacts | null, dash: string): string {
  const raw = facts?.wifiMac?.trim();
  if (!raw) return dash;
  const hex = raw.replace(/[^0-9a-fA-F]/g, "");
  if (hex.length === 12) {
    const parts = hex.toLowerCase().match(/.{2}/g);
    if (parts?.length === 6) return parts.join(":");
  }
  return raw.toLowerCase();
}

export function linkText(
  facts: DeviceFacts | null,
  host: string,
  labels: { direct: string; ap: string; sta: string },
): string {
  if (facts?.wifiMode === "ap") {
    return facts.wifiIp ? `${labels.ap} · ${facts.wifiIp}` : labels.ap;
  }
  if (facts?.wifiMode === "sta") {
    if (facts.wifiSsid) return `${labels.sta} · ${facts.wifiSsid}`;
    if (facts.wifiIp) return `${labels.sta} · ${facts.wifiIp}`;
    return labels.sta;
  }
  // Radio idle: the page is on the direct link (hotspot or USB NCM, one address).
  if (linkKindOf(host) === "direct") return labels.direct;
  return facts?.wifiIp || host;
}

export function rssiBars(rssi: number | null): 0 | 1 | 2 | 3 {
  if (rssi == null) return 0;
  if (rssi >= -55) return 3;
  if (rssi >= -70) return 2;
  return 1;
}
