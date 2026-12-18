import { useEffect, useRef, useState } from "react";
import { NavLink, Outlet, useLocation, useMatch, useNavigate } from "react-router-dom";
import { eventsUrl, factsFromStats, factoryResetDevice, forgetDevice, otaTargetOf, parseBoardEvent, parseImuSamplesEvent, readInstallState, readModuleState, refreshStatusSnapshot, speakerFactsFrom } from "../client/device";
import { authSessions } from "../client/session";
import { eventAlertText, isCaptureDiskFull, moduleOtaFailedText } from "../i18n/text";
import { useI18n } from "../i18n/useI18n";
import { AddDeviceDialog } from "../pages/AddDeviceDialog";
import { ConfirmDialog } from "../pages/ConfirmDialog";
import { DeviceLoginDialog } from "../pages/DeviceLoginPage";
import { HOTSPOT_HOST, isManagedHost, linkKindOf } from "../model/board";
import { confirmCaptureIntentFromEvent, useBoardStore } from "../store/useBoardStore";
import { useDeviceAuthStore } from "../store/useDeviceAuthStore";
import { DeviceEntry } from "./DeviceEntry";
import { EventToast } from "./EventToast";
import { onEventNotice } from "./eventNotice";
import { rememberWorkspace } from "./lastWorkspace";
import { workspaceTabs } from "./pages";

export function AppShell() {
  const { t, locale, setPreference } = useI18n();
  const navigate = useNavigate();
  const host = useBoardStore((state) => state.host);
  const devices = useBoardStore((state) => state.devices);
  const probing = useBoardStore((state) => state.probing);
  const link = useBoardStore((state) => state.link);
  const patchFacts = useBoardStore((state) => state.patchFacts);
  const selectDevice = useBoardStore((state) => state.selectDevice);
  const refreshDevices = useBoardStore((state) => state.refreshDevices);
  const removeDevice = useBoardStore((state) => state.removeDevice);
  const clearFacts = useBoardStore((state) => state.clearFacts);
  const refresh = useBoardStore((state) => state.refresh);
  const sessions = useDeviceAuthStore((state) => state.sessions);
  const mustChange = useDeviceAuthStore((state) => state.mustChange);
  const authed = Boolean(sessions[host]);
  const ready = authed && !mustChange;
  const [adding, setAdding] = useState(false);
  const [loginOpen, setLoginOpen] = useState(false);
  const dismissedHost = useRef<string | null>(null);
  /** The logged-in device the user was on before adding another one. */
  const returnHost = useRef<string | null>(null);
  const startAdding = () => {
    if (sessions[host]) returnHost.current = host;
    setAdding(true);
  };
  const tRef = useRef(t);
  tRef.current = t;
  const [eventAlert, setAlertState] = useState<{
    id: number;
    text: string;
    tone: "info" | "warn";
  } | null>(null);
  const alertSeq = useRef(0);
  const setEventAlert = (alert: { text: string; tone: "info" | "warn" } | null) => {
    setAlertState(alert ? { ...alert, id: ++alertSeq.current } : null);
  };
  const setEventAlertRef = useRef(setEventAlert);
  setEventAlertRef.current = setEventAlert;
  useEffect(() => onEventNotice((notice) => setEventAlertRef.current(notice)), []);
  const [menuHost, setMenuHost] = useState<string | null>(null);
  const [confirming, setConfirming] = useState<{ host: string; action: "factory" | "remove" } | null>(
    null,
  );
  const [eventEpoch, setEventEpoch] = useState(0);
  const moduleRefresh = useRef<number | null>(null);
  const moduleFollow = useRef<number | null>(null);
  const moduleLatest = useRef<Record<string, { name: string; data: Record<string, unknown> }>>(
    {},
  );
  const recording = useBoardStore((state) => state.facts?.recording === true);
  const recordingAudio = useBoardStore((state) => state.facts?.recordingAudio === true);
  const onStatus = Boolean(useMatch({ path: "/", end: true }));
  const onPreview = Boolean(useMatch("/preview"));
  const onFiles = Boolean(useMatch("/files"));
  const onTerminal = Boolean(useMatch("/terminal"));
  const onWorkspace = onStatus || onPreview || onFiles || onTerminal;
  const location = useLocation();
  useEffect(() => {
    if (onWorkspace) rememberWorkspace(`${location.pathname}${location.search}`);
  }, [onWorkspace, location.pathname, location.search]);
  const activeName = devices.find((device) => device.host === host)?.name ?? "reGoggles";
  useEffect(() => {
    void refreshDevices();
  }, [refreshDevices]);

  useEffect(() => {
    if (ready) {
      dismissedHost.current = null;
      returnHost.current = null;
      setLoginOpen(false);
    }
  }, [ready]);

  const backToPrevious = () => {
    const previous = returnHost.current;
    returnHost.current = null;
    if (!previous || previous === host || !sessions[previous]) return false;
    if (!useBoardStore.getState().devices.some((device) => device.host === previous)) return false;
    selectDevice(previous);
    void refresh().catch(() => undefined);
    return true;
  };

  useEffect(() => {
    if (!host || !ready || link !== "up") return;
    const token = authSessions()[host]?.token ?? null;
    let socket: WebSocket;
    try {
      socket = new WebSocket(eventsUrl(host, token));
    } catch {
      return;
    }
    let closed = false;
    socket.onclose = () => {
      if (closed) return;
      void refresh()
        .catch(() => undefined)
        .finally(() => {
          if (!closed && useBoardStore.getState().link === "up") {
            setEventEpoch((n) => n + 1);
          }
        });
    };
    socket.onmessage = (frame) => {
      const event = parseBoardEvent(frame.data);
      if (!event) return;
      if (event.name === "ota.progress") {
        const id = Number(event.data.install_id);
        const target = otaTargetOf(event.data.target);
        useBoardStore.getState().setLastOta({
          target,
          installId: Number.isFinite(id) && id > 0 ? id : null,
          state: String(event.data.state ?? ""),
          pct: Number(event.data.pct) || 0,
        });
        if (String(event.data.state ?? "") === "failed" && target === "samd21") {
          void readInstallState(host, "samd21")
            .then((live) => {
              setEventAlert({
                text: moduleOtaFailedText(tRef.current, live.error) ?? tRef.current.events.otaFailed,
                tone: "warn",
              });
            })
            .catch(() => {
              setEventAlert({ text: tRef.current.events.otaFailed, tone: "warn" });
            });
          return;
        }
      }
      if (event.name === "sys.stats") {
        const stats = factsFromStats(event.data);
        if (stats) patchFacts(stats);
        return;
      }
      if (event.name === "ble.overflow" || event.name === "ws.overflow") {
        void refreshStatusSnapshot(host)
          .then((patch) => {
            if (Object.keys(patch).length > 0) patchFacts(patch);
          })
          .catch(() => undefined);
        return;
      }
      if (event.name.startsWith("sys.module.")) {
        // Insertion bounces: a physical seat fires several events within ~3 s.
        // Refresh and the notice both wait for the last edge, otherwise Slot 2
        // can flash "removed" in the middle of a seat.
        moduleLatest.current[event.name] = event;
        if (moduleRefresh.current != null) window.clearTimeout(moduleRefresh.current);
        moduleRefresh.current = window.setTimeout(() => {
          moduleRefresh.current = null;
          if (closed) return;
          const pending = moduleLatest.current;
          moduleLatest.current = {};
          const notices = Object.values(pending);
          void readModuleState(host)
            .then((patch) => {
              if (!closed) patchFacts(patch);
            })
            .catch(() => undefined)
            .finally(() => {
              if (closed) return;
              for (const item of notices) {
                const alert = eventAlertText(tRef.current, item.name, item.data);
                if (alert) setEventAlert(alert);
              }
              const cameraSeated = notices.some((item) => {
                if (item.name !== "sys.module.1") return false;
                const status = `${item.data.status ?? ""}`;
                return status === "present_on" || status === "present_off";
              });
              if (!cameraSeated) return;
              if (moduleFollow.current != null) window.clearTimeout(moduleFollow.current);
              moduleFollow.current = window.setTimeout(() => {
                moduleFollow.current = null;
                if (closed) return;
                void readModuleState(host)
                  .then((patch) => {
                    if (!closed) patchFacts(patch);
                  })
                  .catch(() => undefined);
              }, 2000);
            });
        }, 400);
        return;
      } else if (event.name === "audio.state") {
        const speaker = speakerFactsFrom(event.data);
        if (speaker) patchFacts(speaker);
        return;
      }
      if (event.name === "capture.state") {
        const types = Array.isArray(event.data.types)
          ? event.data.types.map((item) => String(item))
          : [];
        const active = event.data.active === true;
        const hasVideo = types.includes("video0") || types.includes("video1");
        const elapsed = event.data.elapsed_s;
        const elapsedS =
          typeof elapsed === "number" && Number.isFinite(elapsed) ? elapsed : null;
        const recording = active && hasVideo;
        const recordingAudio = active && types.includes("audio") && !hasVideo;
        confirmCaptureIntentFromEvent({ active, recording, recordingAudio });
        patchFacts({
          recording,
          recordingAudio,
          ...(elapsedS != null ? { captureElapsedS: elapsedS } : {}),
          imuLive: active ? false : undefined,
        });
        const reason = typeof event.data.reason === "string" ? event.data.reason : "";
        const error = typeof event.data.error === "string" ? event.data.error : "";
        if (isCaptureDiskFull(error, reason)) {
          setEventAlert({ text: tRef.current.events.storageFull, tone: "warn" });
        }
        return;
      }
      if (event.name === "imu.samples") {
        const sample = parseImuSamplesEvent(event.data);
        if (sample) patchFacts({ imuSample: sample, imuLive: true });
        return;
      }
      if (event.name === "imu.live") {
        patchFacts({ imuLive: event.data.on === true });
        return;
      }
      if (event.name === "sys.name") {
        const name = typeof event.data.name === "string" ? event.data.name.trim() : "";
        if (name) {
          useBoardStore.getState().renameDevice(host, name);
          patchFacts({ displayName: name });
        }
        return;
      }
      if (event.name === "sys.health") {
        const level = typeof event.data.level === "string" ? event.data.level : null;
        const previous = useBoardStore.getState().facts?.healthLevel;
        if (level) patchFacts({ healthLevel: level });
        if (level && level !== previous && (level === "warn" || level === "crit")) {
          const alert = eventAlertText(tRef.current, event.name, event.data);
          if (alert) setEventAlert(alert);
        }
        return;
      }
      const alert = eventAlertText(tRef.current, event.name, event.data);
      if (alert) setEventAlert(alert);
    };
    return () => {
      closed = true;
      if (moduleRefresh.current != null) {
        window.clearTimeout(moduleRefresh.current);
        moduleRefresh.current = null;
      }
      if (moduleFollow.current != null) {
        window.clearTimeout(moduleFollow.current);
        moduleFollow.current = null;
      }
      moduleLatest.current = {};
      socket.close();
    };
  }, [ready, host, link, patchFacts, refresh, eventEpoch]);
  useEffect(() => {
    if (!host || link !== "down") return;
    const timer = window.setInterval(() => {
      void refresh().catch(() => undefined);
    }, 4000);
    return () => window.clearInterval(timer);
  }, [host, link, refresh]);
  useEffect(() => {
    setEventAlert(null);
  }, [host]);

  useEffect(() => {
    const close = () => setMenuHost(null);
    document.addEventListener("click", close);
    return () => document.removeEventListener("click", close);
  }, []);

  return (
    <div className="studio-pc">
    <div className={ready ? "web-browser-shell" : "web-browser-shell is-entry-locked"}>
      <header className="web-topbar">
        <div className="web-brand">
          <span className="web-brand-mark" aria-hidden="true">
            re
          </span>
          <strong>reGoggles</strong>
          <small>{t.brand.pc}</small>
        </div>
        <div className="web-language-switch" role="group" aria-label={t.settings.language}>
            <button
              type="button"
              className={locale === "zh" ? "is-active" : undefined}
              onClick={() => setPreference("zh")}
            >
              {t.settings.zh}
            </button>
            <button
              type="button"
              className={locale === "en" ? "is-active" : undefined}
              onClick={() => setPreference("en")}
            >
              {t.settings.en}
            </button>
          </div>
      </header>
      <div className="web-body">
        <aside className="web-sidebar">
          <div className="web-sidebar-heading">
            <div className="web-sidebar-title-row">
              <strong>
                {t.devices.title}
                <em className="web-device-count">{devices.length}</em>
              </strong>
              <div className="web-device-tools">
                <button
                  type="button"
                  aria-label={t.devices.refresh}
                  title={t.devices.refresh}
                  disabled={probing}
                  onClick={() => void refreshDevices()}
                >
                  <svg viewBox="0 0 24 24" aria-hidden="true">
                    <path d="M20 11a8 8 0 0 0-14.3-4.9L3 9m0-5v5h5M4 13a8 8 0 0 0 14.3 4.9L21 15m0 5v-5h-5" />
                  </svg>
                </button>
                <button
                  type="button"
                  aria-label={t.devices.add}
                  title={t.devices.add}
                  onClick={startAdding}
                >
                  <svg viewBox="0 0 24 24" aria-hidden="true">
                    <path d="M12 5v14M5 12h14" />
                  </svg>
                </button>
              </div>
            </div>
          </div>
          <div className="web-sidebar-devices" aria-label={t.devices.title}>
            {devices.map((device) => (
              <DeviceEntry
                key={device.instance ?? device.host}
                device={device}
                active={device.host === host}
                menuOpen={menuHost === device.host}
                onSelect={() => {
                  setMenuHost(null);
                  selectDevice(device.host);
                  if (sessions[device.host]) {
                    dismissedHost.current = null;
                    setLoginOpen(false);
                    void refresh().catch(() => undefined);
                    return;
                  }
                  dismissedHost.current = null;
                  setLoginOpen(true);
                }}
                onToggleMenu={() => {
                  if (!sessions[device.host]) return;
                  setMenuHost((current) => (current === device.host ? null : device.host));
                }}
                onFactory={() => {
                  if (!sessions[device.host]) return;
                  selectDevice(device.host);
                  setMenuHost(null);
                  setConfirming({ host: device.host, action: "factory" });
                }}
                onRemove={() => {
                  if (!isManagedHost(device.host) || !sessions[device.host]) return;
                  selectDevice(device.host);
                  setMenuHost(null);
                  setConfirming({ host: device.host, action: "remove" });
                }}
              />
            ))}
          </div>
          <button
            type="button"
            className="web-export-devices"
            onClick={() => {
              const heading =
                locale === "en"
                  ? ["Device name", "Discovery status", "Connection", "IP address"]
                  : ["设备名称", "发现状态", "连接方式", "IP 地址"];
              const rows = devices.map((device) => [
                device.name,
                device.seen === "online"
                  ? t.devices.found
                  : device.seen === "offline"
                    ? t.devices.missing
                    : t.devices.pending,
                linkKindOf(device.host) === "direct" ? t.devices.direct : t.devices.lan,
                device.host,
              ]);
              const csvValue = (value: string) => `"${value.replace(/"/g, '""')}"`;
              const csv =
                "\uFEFF" +
                [heading, ...rows].map((row) => row.map(csvValue).join(",")).join("\r\n");
              const url = URL.createObjectURL(new Blob([csv], { type: "text/csv;charset=utf-8" }));
              const link = document.createElement("a");
              link.href = url;
              link.download = `regoggles-devices-${new Date().toISOString().slice(0, 10)}.csv`;
              document.body.append(link);
              link.click();
              link.remove();
              window.setTimeout(() => URL.revokeObjectURL(url), 1000);
            }}
          >
            <svg viewBox="0 0 24 24" aria-hidden="true">
              <path d="M12 3v12m0 0 4-4m-4 4-4-4M4 16v4h16v-4" />
            </svg>
            {t.devices.export}
          </button>
        </aside>
        <main className="web-content">
          {ready ? (
            <div className="device-drawer">
              {onWorkspace ? (
                <>
                  <div className="studio-web-device-banner">
                    <h2>{activeName}</h2>
                  </div>
                  <div className="drawer-head-tabs">
                    <div className="drawer-title-tabs" role="tablist">
                      {workspaceTabs.map((page) => (
                        <NavLink
                          key={page.path}
                          to={page.path}
                          end={page.end}
                          role="tab"
                          className={({ isActive }) => (isActive ? "is-active" : undefined)}
                        >
                          {t.workspace[page.id]}
                          {page.id === "preview" && (recording || recordingAudio) ? (
                            <i className="recdot" aria-hidden="true" />
                          ) : null}
                        </NavLink>
                      ))}
                    </div>
                  </div>
                </>
              ) : null}
              <Outlet />
            </div>
          ) : null}
        </main>
      </div>
      {ready ? null : (
        <div className="studio-web-entry-stage">
          <div className="studio-web-entry-card">
            <div className="studio-web-entry-visual">
              <img src="/goggles/regoggles-oblique.png" alt="" />
            </div>
            <h2>{mustChange ? t.login.firstTitle : t.login.entryTitle}</h2>
            <p>{mustChange ? t.login.firstBody : t.login.locked}</p>
            <button
              type="button"
              className="web-primary"
              onClick={() => {
                dismissedHost.current = null;
                if (!useBoardStore.getState().host) {
                  useBoardStore.getState().addDevice(HOTSPOT_HOST);
                }
                setLoginOpen(true);
              }}
            >
              {t.login.unlock}
            </button>
            <button
              type="button"
              className="web-entry-add"
              onClick={() => {
                setLoginOpen(false);
                setAdding(true);
              }}
            >
              {t.devices.add}
            </button>
          </div>
        </div>
      )}
      {ready && eventAlert ? (
        <EventToast
          key={eventAlert.id}
          text={eventAlert.text}
          tone={eventAlert.tone}
          closeLabel={t.devices.close}
          onDone={() => setAlertState(null)}
        />
      ) : null}
      <DeviceLoginDialog
        open={loginOpen && !ready && !adding}
        onClose={() => {
          setLoginOpen(false);
          if (backToPrevious()) return;
          dismissedHost.current = host;
        }}
        onAddDevice={() => {
          setLoginOpen(false);
          setAdding(true);
        }}
      />
      <AddDeviceDialog
        open={adding}
        onClose={() => setAdding(false)}
        onAdded={() => {
          dismissedHost.current = null;
          setLoginOpen(true);
        }}
      />
      {confirming ? (
        <ConfirmDialog
          title={confirming.action === "factory" ? t.deviceMenu.factoryAsk : t.deviceMenu.removeAsk}
          body={confirming.action === "factory" ? t.deviceMenu.factoryBody : t.deviceMenu.removeBody}
          danger
          onCancel={() => setConfirming(null)}
          onAccept={() => {
            const target = confirming.host;
            const factory = confirming.action === "factory";
            setConfirming(null);
            void (factory ? factoryResetDevice(target) : forgetDevice(target, false))
              .catch(() => undefined)
              .finally(() => {
                clearFacts();
                if (!factory) removeDevice(target);
                navigate("/");
              });
          }}
        />
      ) : null}
    </div>
    </div>
  );
}
