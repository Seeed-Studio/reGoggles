import { DeviceProtocolError, samd21SelftestFailureOf } from "../client/device";
import { DeviceHttpError } from "../client/http";
import { BoardError } from "../client/preview";
import type { PreviewNotice } from "../model/preview";
import type { Messages } from "./zh";

export function previewText(t: Messages, status: PreviewNotice): string {
  if (status.code === "unreachable") return t.preview.unreachable(status.host);
  if (status.code === "failed") {
    return status.detail ? t.preview.failedDetail(status.detail) : t.preview.failed;
  }
  return t.preview[status.code];
}

export function eventAlertText(
  t: Messages,
  name: string,
  data: Record<string, unknown>,
): { text: string; tone: "info" | "warn" } | null {
  if (name === "thermal.critical") return { text: t.events.overheat, tone: "warn" };
  if (name === "thermal.throttle") {
    const recovered = data.level === 0 || data.level === "0";
    return recovered
      ? { text: t.events.thermalOk, tone: "info" }
      : { text: t.events.thermal, tone: "warn" };
  }
  if (name === "net.disconnected" || name === "wifi.disconnected") {
    return { text: t.events.netDown, tone: "warn" };
  }
  if (name === "net.connected" || name === "wifi.connected") {
    return { text: t.events.netUp, tone: "info" };
  }
  if (name === "net.connect_failed" || name === "wifi.connect_failed") {
    return { text: t.events.netFail, tone: "warn" };
  }
  if (name === "ota.progress") {
    const state = String(data.state ?? "");
    if (state === "done") return { text: t.events.otaDone, tone: "info" };
    if (state === "failed") {
      const module = moduleOtaFailedText(t, data.error ?? data.last_error);
      return { text: module ?? t.events.otaFailed, tone: "warn" };
    }
    return null;
  }
  if (name === "camera.stream.down") {
    // A module unplug is not a camera crash: the firmware raises
    // `camera.stream.down` with `reason: "module-power-off" | "module-removed"`
    // when the user pulls the expansion module (`5e44173`). Telling them to
    // "stop and start again" would be wrong - nothing can restart the stream
    // until the module is seated. Slot 1's camera registers itself a second
    // or two later, without a reboot.
    const reason = `${data.reason ?? ""}`;
    if (reason === "module-power-off" || reason === "module-removed") {
      return { text: t.events.moduleRemoved, tone: "info" };
    }
    return { text: t.events.cameraDown, tone: "warn" };
  }
  if (name === "camera.stream.up") return { text: t.events.cameraUp, tone: "info" };
  if (name.startsWith("sys.module.")) {
    const status = `${data.status ?? ""}`;
    if (status === "gpio_fault") return { text: t.events.slotFault, tone: "warn" };
    // Slot 1 removal is already reported by camera.stream.down; slot 2 is not.
    if (status === "absent") {
      return name === "sys.module.2" || name.endsWith(".2")
        ? { text: t.events.moduleRemoved, tone: "info" }
        : null;
    }
    return { text: t.events.moduleInserted, tone: "info" };
  }
  if (name === "camera.record.error") return { text: t.events.recordError, tone: "warn" };
  if (name === "sys.health") {
    if (data.level === "crit") return { text: t.events.healthCrit, tone: "warn" };
    if (data.level === "warn") return { text: t.events.healthWarn, tone: "warn" };
    return null;
  }
  if (name === "net.radio") {
    const on = data.on === true || data.on === 1 || data.on === "1";
    return on ? null : { text: t.events.radioOff, tone: "warn" };
  }
  if (name === "sys.factory.reset") {
    return { text: t.events.factoryReset, tone: "warn" };
  }
  return null;
}

export function moduleOtaFailedText(t: Messages, raw: unknown): string | null {
  const fail = samd21SelftestFailureOf(raw);
  if (!fail) return null;
  if (fail.kind === "rolledBack") return t.upgrade.moduleRolledBack(fail.slot);
  if (fail.kind === "needsSwd") return t.upgrade.moduleNeedsSwd(fail.slot);
  return t.upgrade.moduleSelftestFailed;
}

export function isCaptureDiskFull(detail: string, reason = ""): boolean {
  if (reason.trim().toLowerCase() === "storage_full") return true;
  const text = detail.toLowerCase();
  return text.includes("storage_full") || text.includes("storage low") || text.includes("storage full");
}

export function noticeText(t: Messages, error: unknown): string {
  if (error instanceof DeviceProtocolError) return t.errors.protocolPending;
  if (error instanceof DeviceHttpError) {
    if (error.code === "unreachable") return t.errors.unreachable(error.detail || "");
    if (error.code === "unauthorized") return t.errors.unauthorized;
    if (error.code === "badBody") return t.errors.badBody;
    if (isCaptureDiskFull(error.detail)) return t.errors.storageFull;
    if (error.detail === "not-started") return t.upgrade.notStarted;
    const module = moduleOtaFailedText(t, error.detail);
    if (module) return module;
    return t.errors.rejected(error.detail);
  }
  if (error instanceof BoardError) {
    if (error.code === "unreachable") return t.preview.unreachable(error.host);
    return t.preview[error.code];
  }
  if (error instanceof DOMException && error.name === "AbortError") return t.preview.stopped;
  return t.preview.failed;
}
