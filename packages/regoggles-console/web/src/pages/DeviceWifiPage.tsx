import { useEffect, useState, type FormEvent } from "react";
import {
  connectWifiSta,
  disconnectWifiSta,
  forgetStaProfile,
  listStaProfiles,
  probeReachable,
  readWifiRadio,
  readWifiStatus,
  requestWifiSta,
  restoreStaProfiles,
  saveStaNetwork,
  saveStaProfile,
  scanWifi,
  setWifiRadio,
  startWifiAp,
  stopWifiAp,
  waitUntilApDown,
  waitUntilReachable,
  waitUntilStaDown,
  type StaProfile,
  type WifiScanNetwork,
  type WifiStatus,
} from "../client/device";
import { DeviceProtocolError } from "../client/device";
import { DeviceHttpError, pageIsLocal } from "../client/http";
import { authSessions, setHostAuth } from "../client/session";
import { useI18n } from "../i18n/useI18n";
import { HOTSPOT_HOST, isBoardHost } from "../model/board";
import { useBoardStore } from "../store/useBoardStore";
import { readWifiSettings, writeWifiSettings, type WifiMode } from "../store/wifiSettings";
import { ConfirmDialog } from "./ConfirmDialog";
import { CopyButton, DeviceSettingFrame, SettingToggle } from "./DeviceSettingFrame";

const AP_PSK = "regoggles-ap";
const MANUAL = "manual";
const HANDOFF_MS = 10 * 60 * 1000;

interface Handoff {
  from: string;
  ssid: string;
  timedOut: boolean;
  /** Wait for the hotspot address, or for the glasses on the router. */
  target: "ap" | "sta";
}

const pause = (ms: number) => new Promise((resolve) => window.setTimeout(resolve, ms));

function unreachable(error: unknown): boolean {
  return error instanceof DeviceHttpError && error.code === "unreachable";
}

function apSsidOf(status: WifiStatus | null): string {
  if (status?.mode === "ap" && status.ssid) return status.ssid;
  const hex = (status?.mac ?? "").replace(/[^0-9a-fA-F]/g, "");
  if (hex.length >= 4) return `reGoggles-${hex.slice(-4).toLowerCase()}`;
  return "reGoggles";
}

export function DeviceWifiPage() {
  const host = useBoardStore((state) => state.host);
  const refresh = useBoardStore((state) => state.refresh);
  const { t } = useI18n();
  const saved = readWifiSettings(host);
  const [status, setStatus] = useState<WifiStatus | null>(null);
  const [view, setView] = useState<WifiMode>(saved.mode);
  const [ssid, setSsid] = useState(saved.ssid);
  const [picked, setPicked] = useState(saved.ssid || MANUAL);
  const [password, setPassword] = useState("");
  const [networks, setNetworks] = useState<WifiScanNetwork[]>([]);
  const [profiles, setProfiles] = useState<StaProfile[]>([]);
  const [radioOn, setRadioOn] = useState<boolean | null>(null);
  const [feedback, setFeedback] = useState("");
  const [busy, setBusy] = useState(false);
  const [confirm, setConfirm] = useState<
    "ap" | "stop-ap" | "sta-switch" | "saved-switch" | "ap-to-sta" | null
  >(null);
  const [pendingSaved, setPendingSaved] = useState("");
  const [handoff, setHandoff] = useState<Handoff | null>(null);
  const [handedOff, setHandedOff] = useState<"ap" | "sta" | null>(null);
  const [foundIp, setFoundIp] = useState("");

  const adoptFoundHost = async (from: string, found: string, target: "ap" | "sta") => {
    const sessions = authSessions();
    const carried = sessions[from];
    if (carried?.token && !sessions[found]) {
      setHostAuth(found, carried.username, carried.token);
    }
    setHandoff(null);
    setFoundIp("");
    setHandedOff(target);
    if (!pageIsLocal() && found !== location.hostname) {
      window.location.assign(`http://${found}/`);
      return;
    }
    await useBoardStore.getState().placeDevice(found);
  };

  useEffect(() => {
    if (!handoff || handoff.timedOut) return;
    let alive = true;
    const deadline = Date.now() + HANDOFF_MS;
    const from = handoff.from;
    const target = handoff.target;
    void (async () => {
      const findAp = async () => ((await probeReachable(HOTSPOT_HOST)) ? HOTSPOT_HOST : null);
      const findSta = async () => {
        if (await probeReachable(from)) {
          const live = await readWifiStatus(from).catch(() => null);
          if (live?.mode === "sta") return from;
        }
        const seen = new Set<string>([from]);
        const tryHost = async (candidate: string) => {
          if (!isBoardHost(candidate) || seen.has(candidate)) return null;
          seen.add(candidate);
          return (await probeReachable(candidate)) ? candidate : null;
        };
        const hit = await tryHost(HOTSPOT_HOST);
        if (hit) return hit;
        for (const device of useBoardStore.getState().devices) {
          const next = await tryHost(device.host);
          if (next) return next;
        }
        for (const candidate of Object.keys(authSessions())) {
          const next = await tryHost(candidate);
          if (next) return next;
        }
        return null;
      };
      while (alive && Date.now() < deadline) {
        const found = target === "ap" ? await findAp() : await findSta();
        if (found && alive) {
          await adoptFoundHost(from, found, target);
          return;
        }
        await pause(2000);
      }
      if (alive) setHandoff((current) => (current ? { ...current, timedOut: true } : current));
    })();
    return () => {
      alive = false;
    };
    // adoptFoundHost is stable for the life of this host.
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [handoff]);

  /** On Wi-Fi the page is about to lose the glasses; wait at the other address. */
  const beginHandoff = (target: "ap" | "sta", name: string): boolean => {
    if (target === "ap" && host === HOTSPOT_HOST) return false;
    setFeedback("");
    setHandedOff(null);
    setFoundIp("");
    setHandoff({ from: host, ssid: name, timedOut: false, target });
    return true;
  };

  useEffect(() => {
    const last = readWifiSettings(host);
    setSsid(last.ssid);
    setPicked(last.ssid || MANUAL);
    setPassword("");
    setFeedback("");
    setNetworks([]);
    setProfiles([]);
    setRadioOn(null);
    void loadStatus();
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [host]);

  const fail = (error: unknown) => {
    if (error instanceof DeviceProtocolError) {
      setFeedback(t.errors.protocolPending);
      return;
    }
    if (error instanceof DeviceHttpError && error.code === "unreachable") {
      setFeedback(t.login.unreachable);
      return;
    }
    if (error instanceof DeviceHttpError) {
      setFeedback(t.errors.rejected(error.detail));
      return;
    }
    setFeedback(t.errors.rejected(""));
  };

  const loadStatus = async () => {
    try {
      const next = await readWifiStatus(host);
      setStatus(next);
      if (next.mode === "ap" || next.mode === "sta") setView(next.mode);
      if (next.mode === "sta" && next.ssid) {
        setSsid(next.ssid);
        setPicked(next.ssid);
        writeWifiSettings(host, {
          mode: "sta",
          connected: true,
          network: next.ssid,
          ssid: next.ssid,
        });
      }
      if (next.mode === "sta") void scan();
      void readWifiRadio(host).then(setRadioOn).catch(() => setRadioOn(null));
      void listStaProfiles(host).then(setProfiles).catch(() => setProfiles([]));
    } catch {
      // Keep the last reading if the glasses are not ready.
    }
  };

  const afterChange = async () => {
    try {
      await refresh();
    } catch {
      setFeedback(t.deviceMenu.wifiRecovering);
      await waitUntilReachable(host).catch(() => false);
      await refresh().catch(() => undefined);
    }
    await loadStatus();
  };

  /**
   * Turn the hotspot on.
   *
   * Firmware v0.0.4 keeps the STA guard (`wifi.c`: `wifi.ap.start` returns 409
   * while `mode == WIFI_STA`), so a board that is on a router has to be told to
   * drop that link first. What changed is that the USB NCM port now carries the
   * hotspot's own address (`usb-mode.sh`: usb0 = 192.168.9.1/32), so the page
   * cannot look at its host and know whether dropping wlan0 will drop *this*
   * connection. It has to find out by trying:
   *
   *   1. ask for the AP — if the board accepts, done (it was idle);
   *   2. otherwise drop the STA link and ask again. If this page survives step
   *      2 it is on the cable and the retry's reply lands; if the page dies it
   *      was on wlan0, which means the radio is being repurposed into the
   *      hotspot right now — the same user action either way: join the hotspot.
   */
  const startAp = async () => {
    if (busy) return;
    setBusy(true);
    setFeedback("");
    const name = apSsidOf(status);
    const markStarted = () => {
      writeWifiSettings(host, {
        mode: "ap",
        connected: true,
        network: name,
        ssid: name,
      });
      setView("ap");
      setStatus((prev) =>
        prev
          ? { ...prev, mode: "ap", ssid: name, ip: "192.168.9.1" }
          : { mode: "ap", ssid: name, ip: "192.168.9.1", rssi: 0, mac: "" },
      );
    };
    /** The page was dropped mid-flight: only the "join it" instruction is left. */
    const assumeStarted = () => {
      writeWifiSettings(host, {
        mode: "ap",
        connected: true,
        network: name,
        ssid: name,
      });
      setView("ap");
      if (!beginHandoff("ap", name)) setFeedback(t.deviceMenu.wifiApStarted(name));
    };
    /** Start the AP, reporting whether the call reached the board at all. */
    const attempt = async (): Promise<"started" | "dropped" | "refused"> => {
      try {
        await startWifiAp(host, { psk: AP_PSK });
        return "started";
      } catch (error) {
        if (unreachable(error)) return "dropped";
        if (error instanceof DeviceHttpError && error.code === "rejected") {
          return "refused";
        }
        throw error;
      }
    };

    try {
      const first = await attempt();
      if (first === "dropped") {
        assumeStarted();
        return;
      }
      if (first === "started") {
        markStarted();
        if (!beginHandoff("ap", name)) setFeedback(t.deviceMenu.wifiApStarted(name));
        return;
      }

      // Refused: the board is still on a router. Drop that link (a no-op when
      // there is none) and ask again.
      try {
        await disconnectWifiSta(host);
      } catch (error) {
        if (unreachable(error)) {
          // We were on wlan0, so the radio is being turned around right now.
          assumeStarted();
          return;
        }
        throw error;
      }
      // A dropped page here means the link went away; the retry below is still
      // the right next move.
      await waitUntilStaDown(host).catch(() => undefined);

      const second = await attempt();
      if (second === "dropped") {
        assumeStarted();
        return;
      }
      if (second === "refused") {
        setFeedback(t.deviceMenu.wifiApManual);
        return;
      }
      markStarted();
      if (!beginHandoff("ap", name)) setFeedback(t.deviceMenu.wifiApStarted(name));
    } catch (error) {
      fail(error);
    } finally {
      setBusy(false);
    }
  };

  /**
   * Leave the hotspot and join a router.
   *
   * App does this over BLE (`_stopApFirst` then `wifi.sta.connect`). Web has
   * no BLE: USB keeps this page, so the same sequence lands. Over the hotspot
   * the firmware still 409s `wifi.sta.connect`, so the page saves the network,
   * then `wifi.radio {on:true}` which `sta_launch` already uses to tear the
   * hotspot down and rejoin. The computer then has to join that router too.
   */
  const joinFromAp = async (ssidName: string, psk?: string) => {
    setFeedback(t.deviceMenu.wifiConnecting);
    if (psk) await saveStaNetwork(host, ssidName, psk).catch(() => undefined);
    try {
      await requestWifiSta(host, ssidName, psk);
    } catch (error) {
      if (unreachable(error)) {
        beginHandoff("sta", ssidName);
        return;
      }
      try {
        await setWifiRadio(host, true);
      } catch (radioError) {
        if (unreachable(radioError)) {
          beginHandoff("sta", ssidName);
          return;
        }
        await stopWifiAp(host);
      }
    }
    await pause(300);
    if (!(await probeReachable(host))) {
      beginHandoff("sta", ssidName);
      return;
    }
    await waitUntilApDown(host).catch(() => undefined);
    await pause(3000);
    await connectWifiSta(host, ssidName, psk);
    writeWifiSettings(host, {
      mode: "sta",
      connected: true,
      network: ssidName,
      ssid: ssidName,
    });
    setFeedback(t.deviceMenu.wifiConnectedSaved);
    await afterChange();
  };

  const joinSaved = async (name: string, force = false) => {
    if (busy) return;
    const ssidName = name.trim();
    if (!ssidName) return;
    if (status?.mode === "sta" && status.ssid === ssidName) {
      setFeedback(t.deviceMenu.wifiAlreadyOnSta);
      void afterChange();
      return;
    }
    if (status?.mode === "sta" && status.ssid && status.ssid !== ssidName && !force) {
      setPendingSaved(ssidName);
      setConfirm("saved-switch");
      return;
    }
    if (status?.mode === "ap" && !force) {
      setPendingSaved(ssidName);
      setConfirm("ap-to-sta");
      return;
    }
    setBusy(true);
    setFeedback(t.deviceMenu.wifiConnecting);
    try {
      const live = await readWifiStatus(host);
      if (live.mode === "ap") {
        await joinFromAp(ssidName);
        return;
      }
      await connectWifiSta(host, ssidName);
      writeWifiSettings(host, {
        mode: "sta",
        connected: true,
        network: ssidName,
        ssid: ssidName,
      });
      setFeedback(t.deviceMenu.wifiConnectedSaved);
      await afterChange();
    } catch (error) {
      fail(error);
      await afterChange();
    } finally {
      setBusy(false);
      setPendingSaved("");
    }
  };

  const chosenSsid = picked === MANUAL ? ssid.trim() : picked.trim();

  const connectSta = async (event?: FormEvent, force = false) => {
    event?.preventDefault();
    if (busy) return;
    if (!chosenSsid) {
      setFeedback(t.deviceMenu.wifiNeedSsid);
      return;
    }
    if (status?.mode === "sta" && status.ssid === chosenSsid) {
      setFeedback(t.deviceMenu.wifiAlreadyOnSta);
      void afterChange();
      return;
    }
    if (password.length < 8) {
      setFeedback(t.deviceMenu.wifiNeedPassword);
      return;
    }
    setBusy(true);
    setFeedback("");
    try {
      const live = await readWifiStatus(host);
      if (live.mode === "sta" && live.ssid === chosenSsid) {
        setFeedback(t.deviceMenu.wifiAlreadyOnSta);
        await afterChange();
        return;
      }
      if (live.mode === "sta" && live.ssid && live.ssid !== chosenSsid && !force) {
        setBusy(false);
        setConfirm("sta-switch");
        return;
      }
      if (live.mode === "ap") {
        if (!force) {
          setBusy(false);
          setConfirm("ap-to-sta");
          return;
        }
        await joinFromAp(chosenSsid, password);
        setPassword("");
        return;
      }
      setFeedback(t.deviceMenu.wifiConnecting);
      await connectWifiSta(host, chosenSsid, password);
      writeWifiSettings(host, {
        mode: "sta",
        connected: true,
        network: chosenSsid,
        ssid: chosenSsid,
      });
      setPassword("");
      setFeedback(t.deviceMenu.wifiConnectedSaved);
      await afterChange();
    } catch (error) {
      fail(error);
    } finally {
      setBusy(false);
    }
  };

  const connect = () => {
    if (view === "ap") {
      if (status?.mode === "sta") {
        setConfirm("ap");
        return;
      }
      void startAp();
      return;
    }
    void connectSta();
  };

  const disconnect = async () => {
    if (busy || !status) return;
    if (status.mode === "ap") {
      setConfirm("stop-ap");
      return;
    }
    setBusy(true);
    setFeedback("");
    try {
      await disconnectWifiSta(host);
      await afterChange();
    } catch (error) {
      fail(error);
    } finally {
      setBusy(false);
    }
  };

  const stopAp = async () => {
    setBusy(true);
    setFeedback("");
    try {
      await stopWifiAp(host);
      await afterChange();
    } catch (error) {
      fail(error);
    } finally {
      setBusy(false);
    }
  };

  const scan = async () => {
    try {
      const found = await scanWifi(host);
      setNetworks(found);
    } catch {
      // The dropdown still has the current SSID and a manual entry.
    }
  };

  const live = status?.mode ?? "none";
  const online = live === "ap" || live === "sta";
  const liveLabel =
    live === "ap" ? t.deviceMenu.wifiAp : live === "sta" ? t.deviceMenu.wifiSta : "";
  const current = online && status?.ssid ? `${status.ssid} · ${liveLabel}` : t.deviceMenu.wifiOffline;
  const options = [
    ...networks.map((network) => network.ssid),
    ...(ssid && !networks.some((network) => network.ssid === ssid) ? [ssid] : []),
  ].filter((name, index, list) => name && list.indexOf(name) === index);

  return (
    <DeviceSettingFrame title={t.deviceMenu.wifi}>
      <section className="wifi-settings web-wifi-settings">
        <p>{t.deviceMenu.wifiIntro}</p>
        <div className="wifi-modes web-wifi-modes" role="group" aria-label={t.deviceMenu.wifi}>
          <button
            type="button"
            className={view === "sta" ? "is-active" : undefined}
            aria-pressed={view === "sta"}
            disabled={busy}
            onClick={() => {
              setView("sta");
              setFeedback("");
              setHandedOff(null);
              void scan();
            }}
          >
            <strong>{t.deviceMenu.wifiSta}</strong>
            <small>{t.deviceMenu.wifiStaHint}</small>
          </button>
          <button
            type="button"
            className={view === "ap" ? "is-active" : undefined}
            aria-pressed={view === "ap"}
            disabled={busy}
            onClick={() => {
              setView("ap");
              setFeedback("");
              setHandedOff(null);
            }}
          >
            <strong>{t.deviceMenu.wifiAp}</strong>
            <small>{t.deviceMenu.wifiApHint}</small>
          </button>
        </div>
        <div className="wifi-current web-wifi-current">
          <span>{t.deviceMenu.currentNetwork}</span>
          <strong>{current}</strong>
        </div>
        {radioOn != null ? (
          <SettingToggle
            label={t.deviceMenu.wifiRadio}
            hint={t.deviceMenu.wifiRadioHint}
            checked={radioOn}
            disabled={busy}
            onChange={(next) => {
              setBusy(true);
              void setWifiRadio(host, next)
                .then((on) => {
                  setRadioOn(on);
                  setFeedback(t.deviceMenu.wifiConnectedSaved);
                  return afterChange();
                })
                .catch(fail)
                .finally(() => setBusy(false));
            }}
          />
        ) : null}
        {live === "sta" || profiles.length > 0 ? (
          <div className="wifi-profiles">
            {profiles.length > 0 ? <span>{t.deviceMenu.savedNetworks}</span> : null}
            {profiles.map((profile) => (
              <div className="wifi-profile-row" key={profile.ssid}>
                <strong>
                  {profile.ssid}
                  {profile.connected ? ` · ${t.status.online}` : ""}
                </strong>
                <div className="wifi-profile-actions">
                  <button
                    type="button"
                    disabled={busy || profile.connected}
                    onClick={() => void joinSaved(profile.ssid)}
                  >
                    {t.deviceMenu.useSavedNetwork}
                  </button>
                  <button
                    type="button"
                    disabled={busy}
                    onClick={() => {
                      setBusy(true);
                      void forgetStaProfile(host, profile.ssid)
                        .then(() => afterChange())
                        .catch(fail)
                        .finally(() => setBusy(false));
                    }}
                  >
                    {t.deviceMenu.forgetNetwork}
                  </button>
                </div>
              </div>
            ))}
            {profiles.length > 0 || live === "sta" ? (
              <div className="wifi-actions">
                {profiles.length > 0 ? (
                  <button
                    type="button"
                    disabled={busy}
                    onClick={() => {
                      setBusy(true);
                      void restoreStaProfiles(host)
                        .then(() => {
                          setFeedback(t.deviceMenu.wifiConnectedSaved);
                          return afterChange();
                        })
                        .catch(fail)
                        .finally(() => setBusy(false));
                    }}
                  >
                    {t.deviceMenu.restoreWifi}
                  </button>
                ) : null}
                {live === "sta" ? (
                  <button
                    type="button"
                    disabled={busy}
                    onClick={() => {
                      setBusy(true);
                      void saveStaProfile(host)
                        .then(() => {
                          setFeedback(t.deviceMenu.wifiConnectedSaved);
                          return afterChange();
                        })
                        .catch(fail)
                        .finally(() => setBusy(false));
                    }}
                  >
                    {t.deviceMenu.saveStaProfile}
                  </button>
                ) : null}
              </div>
            ) : null}
          </div>
        ) : null}
        {view === "ap" ? (
          <div className="wifi-ap web-wifi-ap">
            <div>
              <small>{t.deviceMenu.wifiHotspotName}</small>
              <strong>
                {apSsidOf(status)}
                <CopyButton text={apSsidOf(status)} />
              </strong>
            </div>
            <div>
              <small>{t.deviceMenu.wifiHotspotPassword}</small>
              <strong>
                {AP_PSK}
                <CopyButton text={AP_PSK} />
              </strong>
            </div>
            <p>{t.deviceMenu.wifiApOs}</p>
          </div>
        ) : (
          <form className="wifi-sta web-wifi-sta" onSubmit={(event) => void connectSta(event)}>
            <label htmlFor="wifi-ssid">
              {t.deviceMenu.wifiSsid}
              <select
                id="wifi-ssid"
                value={options.includes(picked) ? picked : MANUAL}
                onChange={(event) => {
                  const next = event.target.value;
                  setPicked(next);
                  if (next !== MANUAL) setSsid(next);
                  setFeedback("");
                }}
              >
                {options.map((name) => (
                  <option key={name} value={name}>
                    {name}
                  </option>
                ))}
                <option value={MANUAL}>{t.deviceMenu.wifiManual}</option>
              </select>
            </label>
            {picked === MANUAL ? (
              <label htmlFor="wifi-manual">
                {t.deviceMenu.wifiSsidHint}
                <input
                  id="wifi-manual"
                  name="manualSsid"
                  value={ssid}
                  autoComplete="off"
                  spellCheck={false}
                  placeholder={t.deviceMenu.wifiSsidHint}
                  onChange={(event) => {
                    setSsid(event.target.value);
                    setPicked(MANUAL);
                    setFeedback("");
                  }}
                />
              </label>
            ) : null}
            <label htmlFor="wifi-password">
              {t.deviceMenu.wifiLanPassword}
              <input
                id="wifi-password"
                name="password"
                type="password"
                autoComplete="new-password"
                value={password}
                placeholder={t.deviceMenu.wifiPasswordHint}
                onChange={(event) => {
                  setPassword(event.target.value);
                  setFeedback("");
                }}
              />
            </label>
          </form>
        )}
        {handoff ? (
          <div className="web-wifi-handoff" role="status">
            <strong>
              {handoff.target === "sta"
                ? t.deviceMenu.wifiStaHandoffTitle
                : t.deviceMenu.wifiHandoffTitle}
            </strong>
            <ol>
              <li>
                {handoff.target === "sta"
                  ? t.deviceMenu.wifiStaHandoffJoin(handoff.ssid)
                  : t.deviceMenu.wifiHandoffJoin(handoff.ssid, AP_PSK)}
              </li>
              <li>
                {handoff.target === "sta"
                  ? handoff.timedOut
                    ? t.deviceMenu.wifiStaHandoffSlow
                    : t.deviceMenu.wifiStaHandoffWaiting
                  : handoff.timedOut
                    ? t.deviceMenu.wifiHandoffSlow(HOTSPOT_HOST)
                    : t.deviceMenu.wifiHandoffWaiting(HOTSPOT_HOST)}
              </li>
            </ol>
            {handoff.target === "sta" ? (
              <form
                className="web-wifi-handoff-ip"
                onSubmit={(event) => {
                  event.preventDefault();
                  const next = foundIp.trim();
                  if (!isBoardHost(next)) {
                    setFeedback(t.devices.invalidIp);
                    return;
                  }
                  void adoptFoundHost(handoff.from, next, handoff.target);
                }}
              >
                <label htmlFor="wifi-handoff-ip">
                  {t.deviceMenu.wifiStaHandoffIp}
                  <input
                    id="wifi-handoff-ip"
                    value={foundIp}
                    autoComplete="off"
                    spellCheck={false}
                    placeholder="192.168.9.1"
                    onChange={(event) => setFoundIp(event.target.value)}
                  />
                </label>
                <button type="submit">{t.deviceMenu.wifiStaHandoffOpen}</button>
              </form>
            ) : null}
            <div className="wifi-actions">
              {handoff.timedOut ? (
                <button type="button" onClick={() => setHandoff({ ...handoff, timedOut: false })}>
                  {t.deviceMenu.wifiHandoffRetry}
                </button>
              ) : (
                <span className="web-wifi-handoff-pulse" aria-hidden="true" />
              )}
              <button type="button" onClick={() => setHandoff(null)}>
                {t.deviceMenu.wifiHandoffStop}
              </button>
            </div>
          </div>
        ) : null}
        {handedOff ? (
          <p className="wifi-feedback">
            {handedOff === "ap"
              ? t.deviceMenu.wifiHandoffDone(host)
              : t.deviceMenu.wifiStaHandoffDone(host)}
          </p>
        ) : null}
        <div className="wifi-actions web-wifi-actions">
          <button className="primary" type="button" disabled={busy} onClick={connect}>
            {online && view === live ? t.deviceMenu.wifiReconnect : t.deviceMenu.wifiConnect}
          </button>
          {online ? (
            <button type="button" data-web-wifi-disconnect disabled={busy} onClick={() => void disconnect()}>
              {t.deviceMenu.wifiDisconnect}
            </button>
          ) : null}
        </div>
        <p className="wifi-feedback" role="status">
          {feedback}
        </p>
      </section>
      {confirm ? (
        <ConfirmDialog
          title={
            confirm === "sta-switch" || confirm === "saved-switch" || confirm === "ap-to-sta"
              ? t.deviceMenu.wifiSta
              : t.deviceMenu.switchWifiTitle
          }
          body={
            confirm === "sta-switch" || confirm === "saved-switch"
              ? t.deviceMenu.wifiStaSwitchConfirm
              : confirm === "ap-to-sta"
                ? t.deviceMenu.wifiApToStaConfirm
                : confirm === "ap"
                  ? t.deviceMenu.wifiApStartConfirm
                  : t.deviceMenu.switchWifiConfirm
          }
          danger
          onCancel={() => {
            setConfirm(null);
            setPendingSaved("");
          }}
          onAccept={() => {
            const next = confirm;
            const savedSsid = pendingSaved;
            setConfirm(null);
            if (next === "ap") void startAp();
            else if (next === "sta-switch" || next === "ap-to-sta") {
              if (savedSsid) void joinSaved(savedSsid, true);
              else void connectSta(undefined, true);
            } else if (next === "saved-switch") void joinSaved(savedSsid, true);
            else void stopAp();
          }}
        />
      ) : null}
    </DeviceSettingFrame>
  );
}
