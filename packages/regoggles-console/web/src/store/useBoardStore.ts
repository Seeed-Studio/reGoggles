import { create } from "zustand";
import {
  DeviceProtocolError,
  listPeers,
  probeReachable,
  readDeviceName,
  readDeviceSerial,
  readManifest,
  readStatus,
  type ApiManifest,
  type DeviceFacts,
  type LanPeer,
  type OtaTarget,
} from "../client/device";
import { DeviceHttpError } from "../client/http";
import {
  authSessions,
  clearHostAuth,
  clearHostPassword,
  hostPassword,
  isHostAuthed,
  setHostAuth,
  setHostPassword,
} from "../client/session";
import {
  HOTSPOT_HOST,
  isBoardHost,
  isManagedHost,
  LEGACY_USB_HOST,
  linkKindOf,
  servingBoard,
} from "../model/board";
import { ANONYMOUS_INSTANCE, instanceFromSerial, sameGlasses } from "../model/deviceIdentity";

const HOST_KEY = "regoggles.boardHost";
const DEVICES_KEY = "regoggles.boardDevices";
const PROBE_MS = 3500;
let refreshDevicesAgain = false;

/**
 * How the page reached the glasses. Firmware v0.0.4 put USB NCM on the
 * hotspot's own address, so this is a *presentation* hint derived from the
 * Wi-Fi mode the board reports — not a second connection type and never a
 * host-address comparison.
 */
export type DeviceKind = "direct" | "lan";
export type DeviceSeen = "idle" | "online" | "offline";

export interface BoardDevice {
  id: string;
  host: string;
  name: string;
  kind: DeviceKind;
  seen: DeviceSeen;
  /** `sys.info` serial. Stable across Wi-Fi addresses. */
  serial: string | null;
  /** mDNS instance. Stable across Wi-Fi addresses. */
  instance: string | null;
  /** The user typed this address. A ledger-only row is not. */
  typed: boolean;
}

export interface OtaProgress {
  target: OtaTarget;
  installId: number | null;
  state: string;
  pct: number;
}

interface BoardState {
  host: string;
  devices: BoardDevice[];
  facts: DeviceFacts | null;
  /** Origin from `capture.status` `elapsed_s`. REC and the dock share this. */
  recordStartedAt: number | null;
  audioStartedAt: number | null;
  manifest: ApiManifest | null;
  lastOta: OtaProgress | null;
  link: "idle" | "up" | "down";
  probing: boolean;
  setHost: (host: string) => void;
  selectDevice: (host: string) => void;
  addDevice: (host: string) => boolean;
  /** Add by IP, or move the existing row when the serial is one we already have. */
  placeDevice: (host: string) => Promise<"ok" | "invalid" | "unreachable">;
  renameDevice: (host: string, name: string) => void;
  removeDevice: (host: string) => void;
  refresh: () => Promise<void>;
  refreshDevices: () => Promise<void>;
  clearFacts: () => void;
  setFacts: (facts: DeviceFacts | null) => void;
  patchFacts: (patch: Partial<DeviceFacts>) => void;
  beginRecord: () => void;
  endRecord: () => void;
  beginAudio: () => void;
  endAudio: () => void;
  setLastOta: (lastOta: OtaProgress | null) => void;
}

type CaptureIntent = { kind: "record" | "audio"; on: boolean; at: number };

/** The last click on record or audio. Snapshots read before the glasses
 *  catch up must not flip the button back, so they yield to this until the
 *  firmware reports the same state, or the hold runs out. */
let captureIntent: CaptureIntent | null = null;
const CAPTURE_INTENT_MS = 20_000;

function holdCaptureIntent(facts: DeviceFacts | null): DeviceFacts | null {
  const intent = captureIntent;
  if (!facts || !intent) return facts;
  if (Date.now() - intent.at > CAPTURE_INTENT_MS) {
    captureIntent = null;
    return facts;
  }
  if (intent.kind === "record") {
    return { ...facts, recording: intent.on, ...(intent.on ? { recordingAudio: false } : {}) };
  }
  return { ...facts, recordingAudio: intent.on, ...(intent.on ? { recording: false } : {}) };
}

/** Match firmware console: release the click hold only on `capture.state`. */
export function releaseCaptureIntent() {
  captureIntent = null;
}

export function confirmCaptureIntentFromEvent(event: {
  active: boolean;
  recording: boolean;
  recordingAudio: boolean;
}) {
  const intent = captureIntent;
  if (!intent) return;
  if (intent.kind === "record") {
    if (intent.on && event.recording) captureIntent = null;
    else if (!intent.on && !event.active) captureIntent = null;
    return;
  }
  if (intent.on && event.recordingAudio) captureIntent = null;
  else if (!intent.on && !event.active) captureIntent = null;
}

function startedAtFromElapsed(
  elapsedS: number | null | undefined,
  fallback: number | null,
): number | null {
  if (typeof elapsedS !== "number" || !Number.isFinite(elapsedS)) return fallback;
  const fromFirmware = Date.now() - Math.max(0, elapsedS) * 1000;
  // Firmware console: elapsed_s is the base, local ticks walk between
  // capture.state events. A late snapshot can carry a smaller elapsed_s;
  // keep the earlier origin so the clock never jumps backward.
  if (fallback == null) return fromFirmware;
  return Math.min(fallback, fromFirmware);
}

function captureClockFromFacts(
  facts: DeviceFacts | null,
  prev: { recordStartedAt: number | null; audioStartedAt: number | null },
): { recordStartedAt: number | null; audioStartedAt: number | null } {
  if (facts?.recording === true) {
    return {
      recordStartedAt: startedAtFromElapsed(facts.captureElapsedS, prev.recordStartedAt),
      audioStartedAt: null,
    };
  }
  if (facts?.recordingAudio === true) {
    return {
      recordStartedAt: null,
      audioStartedAt: startedAtFromElapsed(facts.captureElapsedS, prev.audioStartedAt),
    };
  }
  return { recordStartedAt: null, audioStartedAt: null };
}

function kindOf(host: string): DeviceKind {
  return linkKindOf(host);
}

function asDevice(
  host: string,
  name = "reGoggles",
  serial: string | null = null,
  instance: string | null = null,
  typed = false,
): BoardDevice {
  const resolved = instance ?? instanceFromSerial(serial);
  return {
    id: resolved ?? host,
    host,
    name,
    kind: kindOf(host),
    seen: "idle",
    serial,
    instance: resolved,
    typed,
  };
}

function writeDevices(devices: BoardDevice[]) {
  void devices;
  // The sidebar comes from the glasses (the address in use, plus discovery).
  // Older builds kept every typed IP here, so the same unit showed up once
  // per Wi-Fi address. Drop that ledger.
  try {
    localStorage.removeItem(DEVICES_KEY);
  } catch {
    // Private mode can reject storage.
  }
}

function moveSession(from: string, to: string) {
  if (from === to) return;
  const creds = authSessions()[from];
  if (creds && !authSessions()[to]) setHostAuth(to, creds.username, creds.token);
  const password = hostPassword(from);
  if (password && !hostPassword(to)) setHostPassword(to, password);
  clearHostAuth(from);
  clearHostPassword(from);
}

function pickDevice(a: BoardDevice, b: BoardDevice, preferHost?: string): BoardDevice {
  if (a.seen === "online" && b.seen !== "online") return a;
  if (b.seen === "online" && a.seen !== "online") return b;
  if (preferHost && a.host === preferHost) return a;
  if (preferHost && b.host === preferHost) return b;
  return b;
}

/** One row per serial. The dropped address's login follows the kept address. */
function collapseDevices(devices: BoardDevice[], preferHost?: string): BoardDevice[] {
  const kept: BoardDevice[] = [];
  for (const device of devices) {
    const index = kept.findIndex((item) => item.host === device.host || sameGlasses(item, device));
    if (index < 0) {
      kept.push(device);
      continue;
    }
    const previous = kept[index];
    const winner = pickDevice(previous, device, preferHost);
    const loser = winner === previous ? device : previous;
    if (loser.host !== winner.host) moveSession(loser.host, winner.host);
    const serial = winner.serial ?? loser.serial;
    const instance = winner.instance ?? loser.instance ?? instanceFromSerial(serial);
    kept[index] = {
      ...winner,
      serial,
      instance,
      id: instance ?? winner.host,
      name: winner.name !== "reGoggles" ? winner.name : loser.name,
      typed: winner.typed || loser.typed,
    };
  }
  return kept;
}

function retargetHost(before: BoardDevice[], after: BoardDevice[], selected: string): string {
  if (after.some((device) => device.host === selected)) return selected;
  const previous = before.find((device) => device.host === selected);
  if (!previous) return after[0]?.host ?? "";
  return after.find((device) => sameGlasses(device, previous))?.host ?? after[0]?.host ?? "";
}

function applyPeers(devices: BoardDevice[], peers: LanPeer[], querier: string): BoardDevice[] {
  const self = devices.find((device) => device.host === querier);
  let next = devices;
  for (const peer of peers) {
    if (!isBoardHost(peer.host) || !peer.instance || peer.instance === ANONYMOUS_INSTANCE) continue;
    if (self && sameGlasses(self, peer)) continue;
    const match = next.find((device) => device.host === peer.host || sameGlasses(device, peer));
    if (match && !peer.live) {
      next = next.map((device) =>
        device.host === match.host
          ? { ...device, instance: peer.instance ?? device.instance }
          : device,
      );
      continue;
    }
    if (match && peer.live) {
      if (match.host !== peer.host) {
        const occupant = next.find((device) => device.host === peer.host);
        if (occupant && occupant.serial && match.serial && occupant.serial !== match.serial) {
          continue;
        }
        moveSession(match.host, peer.host);
        next = next.filter((device) => device.host !== peer.host);
      }
      next = next.map((device) =>
        device.host === match.host
          ? {
              ...device,
              host: peer.host,
              kind: kindOf(peer.host),
              instance: peer.instance ?? device.instance,
              id: peer.instance ?? device.id,
              name: device.name !== "reGoggles" ? device.name : peer.name || device.name,
              seen: "online",
            }
          : device,
      );
      continue;
    }
    if (next.some((device) => device.host === peer.host)) continue;
    next = [
      ...next,
      {
        ...asDevice(peer.host, peer.name || "reGoggles", null, peer.instance, false),
        seen: peer.live ? "online" : "offline",
      },
    ];
  }
  const live = new Set(
    peers
      .filter((peer) => peer.live && peer.instance)
      .map((peer) => (peer.instance as string).trim().toLowerCase()),
  );
  const marked = next.map((device): BoardDevice => {
    if (device.instance && live.has(device.instance.trim().toLowerCase())) {
      return { ...device, seen: "online" };
    }
    if (device.typed || device.host === querier) return device;
    return { ...device, seen: "offline" };
  });
  return collapseDevices(marked, querier);
}

function writeHost(host: string) {
  try {
    if (!isBoardHost(host)) {
      localStorage.removeItem(HOST_KEY);
      return;
    }
    localStorage.setItem(HOST_KEY, host);
  } catch {
    // Keep the typed address for this visit.
  }
}

function readLegacyHost(): string | null {
  try {
    const saved = localStorage.getItem(HOST_KEY);
    if (saved && isBoardHost(saved)) return saved;
  } catch {
    // Private mode can reject storage.
  }
  return null;
}

function readDevices(): BoardDevice[] {
  writeDevices([]);
  const here = servingBoard();
  const legacy = readLegacyHost();
  const saved = legacy === LEGACY_USB_HOST ? HOTSPOT_HOST : legacy;
  const host = here ?? (saved && isManagedHost(saved) ? saved : null);
  return host ? [asDevice(host, "reGoggles", null, null, true)] : [];
}

function readHost(devices: BoardDevice[]): string {
  const here = servingBoard();
  if (here && devices.some((device) => device.host === here)) return here;
  const legacy = readLegacyHost();
  if (legacy && devices.some((device) => device.host === legacy)) return legacy;
  return devices[0]?.host ?? "";
}

function withTimeout<T>(promise: Promise<T>, ms: number): Promise<T> {
  return new Promise((resolve, reject) => {
    const timer = window.setTimeout(() => reject(new Error("timeout")), ms);
    promise.then(
      (value) => {
        window.clearTimeout(timer);
        resolve(value);
      },
      (error: unknown) => {
        window.clearTimeout(timer);
        reject(error);
      },
    );
  });
}

async function probeHost(
  host: string,
): Promise<{ facts: DeviceFacts | null; reached: boolean; deviceName: string | null }> {
  const reached = await withTimeout(probeReachable(host), PROBE_MS).catch(() => false);
  if (!reached) return { facts: null, reached: false, deviceName: null };
  if (!isHostAuthed(host)) return { facts: null, reached: true, deviceName: null };
  try {
    const facts = await withTimeout(readStatus(host), 8000);
    const named = await withTimeout(readDeviceName(host), 4000).catch(() => null);
    return {
      facts: factsWithName(facts, named?.name ?? null),
      reached: true,
      deviceName: named?.name ?? null,
    };
  } catch (error) {
    if (error instanceof DeviceProtocolError) {
      return { facts: null, reached: true, deviceName: null };
    }
    if (error instanceof DeviceHttpError && error.code !== "unreachable") {
      return { facts: null, reached: true, deviceName: null };
    }
    return { facts: null, reached: true, deviceName: null };
  }
}

function factsWithName(facts: DeviceFacts | null, name: string | null): DeviceFacts | null {
  if (!facts || !name) return facts;
  return { ...facts, displayName: name };
}

function mergeProbe(
  device: BoardDevice,
  facts: DeviceFacts | null,
  reached: boolean,
  deviceName?: string | null,
): BoardDevice {
  const serial = facts?.serial ?? device.serial;
  const instance = instanceFromSerial(serial) ?? device.instance;
  return {
    ...device,
    id: instance ?? device.host,
    seen: reached ? "online" : "offline",
    name: deviceName || (device.name !== "reGoggles" ? device.name : facts?.displayName || device.name),
    serial,
    instance,
  };
}

function publishDevices(
  before: BoardDevice[],
  devices: BoardDevice[],
  selected: string,
): { devices: BoardDevice[]; host: string } {
  const collapsed = collapseDevices(devices, selected);
  const host = retargetHost(before, collapsed, selected);
  writeDevices(collapsed);
  writeHost(host);
  return { devices: collapsed, host };
}

async function claimHost(
  devices: BoardDevice[],
  host: string,
): Promise<{ fromHost: string; serial: string } | null> {
  const hits = (
    await Promise.all(
      devices
        .filter((device) => device.host !== host)
        .map(async (device) => {
          const token = authSessions()[device.host]?.token;
          if (!token) return null;
          try {
            const serial = await withTimeout(readDeviceSerial(host, token), 4000);
            if (!serial) return null;
            return { device, serial };
          } catch {
            return null;
          }
        }),
    )
  ).filter((hit): hit is { device: BoardDevice; serial: string } => hit != null);
  const matched = hits.find((hit) => sameGlasses(hit.device, { serial: hit.serial }));
  if (matched) return { fromHost: matched.device.host, serial: matched.serial };
  if (hits.length === 1 && !hits[0].device.serial && !hits[0].device.instance) {
    return { fromHost: hits[0].device.host, serial: hits[0].serial };
  }
  return null;
}

const seeded = readDevices();

export const useBoardStore = create<BoardState>((set, get) => ({
  host: readHost(seeded),
  devices: seeded,
  facts: null,
  recordStartedAt: null,
  audioStartedAt: null,
  manifest: null,
  lastOta: null,
  link: "idle",
  probing: false,
  setHost: (host) => {
    get().addDevice(host);
  },
  selectDevice: (host) => {
    if (!get().devices.some((device) => device.host === host)) return;
    captureIntent = null;
    set({
      host,
      facts: null,
      recordStartedAt: null,
      audioStartedAt: null,
      manifest: null,
      lastOta: null,
      link: "idle",
    });
    writeHost(host);
  },
  addDevice: (host) => {
    if (!isBoardHost(host)) return false;
    const found = get().devices.find((device) => device.host === host);
    if (!found) {
      set({
        devices: [
          ...get().devices.filter((device) => isHostAuthed(device.host)),
          asDevice(host, "reGoggles", null, null, true),
        ],
      });
    }
    get().selectDevice(host);
    return true;
  },
  placeDevice: async (host) => {
    if (!isBoardHost(host)) return "invalid";
    if (get().devices.some((device) => device.host === host)) {
      get().selectDevice(host);
      return "ok";
    }
    const reached = await withTimeout(probeReachable(host), PROBE_MS).catch(() => false);
    if (!reached) return "unreachable";
    const claim = await claimHost(get().devices, host);
    if (claim) {
      const before = get().devices.filter(
        (device) => device.host === claim.fromHost || !device.typed,
      );
      const next = before.map((device) =>
        device.host === claim.fromHost
          ? {
              ...asDevice(host, device.name, claim.serial, instanceFromSerial(claim.serial), true),
              seen: "online" as const,
            }
          : device,
      );
      moveSession(claim.fromHost, host);
      const published = publishDevices(before, next, host);
      set({
        devices: published.devices,
        host: published.host,
        facts: null,
        manifest: null,
        lastOta: null,
        link: "idle",
      });
      return "ok";
    }
    return get().addDevice(host) ? "ok" : "invalid";
  },
  renameDevice: (host, name) => {
    const nextName = name.trim();
    if (!nextName) return;
    const devices = get().devices.map((device) =>
      device.host === host ? { ...device, name: nextName } : device,
    );
    writeDevices(devices);
    set({ devices });
  },
  removeDevice: (host) => {
    if (!isManagedHost(host)) return;
    clearHostAuth(host);
    const previous = get().host;
    const devices = get().devices.filter((device) => device.host !== host);
    writeDevices(devices);
    const selected = devices.some((device) => device.host === previous)
      ? previous
      : devices[0]?.host ?? "";
    writeHost(selected);
    set({
      devices,
      host: selected,
      facts: selected === previous ? get().facts : null,
      link: selected === previous ? get().link : "idle",
    });
  },
  refresh: async () => {
    const host = get().host;
    if (!host) {
      set({ facts: null, manifest: null, link: "idle" });
      return;
    }
    const reached = await probeReachable(host).catch(() => false);
    if (!reached) {
      set((state) => ({
        facts: null,
        manifest: null,
        link: "down",
        devices: state.devices.map((device) =>
          device.host === host ? { ...device, seen: "offline" } : device,
        ),
      }));
      throw new DeviceHttpError("unreachable", host);
    }
    if (!isHostAuthed(host)) {
      set((state) => ({
        facts: null,
        manifest: null,
        link: "up",
        devices: state.devices.map((device) =>
          device.host === host ? { ...device, seen: "online" } : device,
        ),
      }));
      return;
    }
    try {
      const facts = await readStatus(host);
      const named = await readDeviceName(host).catch(() => null);
      const nextStatus = factsWithName(facts, named?.name ?? null);
      const manifest = await readManifest(host).catch(() => null);
      const before = get().devices;
      const stamped = before.map((device) =>
        device.host === host ? mergeProbe(device, nextStatus, true, named?.name) : device,
      );
      const published = publishDevices(before, stamped, host);
      set((state) => {
        const nextFacts = published.host === host ? holdCaptureIntent(nextStatus) : null;
        return {
          facts: nextFacts,
          manifest: published.host === host ? manifest : null,
          link: "up",
          devices: published.devices,
          host: published.host,
          ...captureClockFromFacts(nextFacts, state),
        };
      });
    } catch (error) {
      if (
        error instanceof DeviceHttpError &&
        (error.code === "unauthorized" || error.code === "mustChange")
      ) {
        set((state) => ({
          facts: null,
          manifest: null,
          link: "up",
          devices: state.devices.map((device) =>
            device.host === host ? { ...device, seen: "online" } : device,
          ),
        }));
        return;
      }
      set((state) => ({
        facts: null,
        manifest: null,
        link: "down",
        devices: state.devices.map((device) =>
          device.host === host ? { ...device, seen: "offline" } : device,
        ),
      }));
      throw error;
    }
  },
  refreshDevices: async () => {
    if (get().probing) {
      refreshDevicesAgain = true;
      return;
    }
    set({ probing: true });
    try {
      const host = get().host;
      const kept = (device: BoardDevice) =>
        device.host === host || !device.typed || isHostAuthed(device.host);
      const current = get().devices.filter(kept);
      const results = await Promise.all(
        current.map(async (device) => {
          const probed = await probeHost(device.host);
          return { host: device.host, ...probed };
        }),
      );
      const stamped = current.map((device) => {
        const result = results.find((item) => item.host === device.host);
        if (!result) return device;
        return mergeProbe(device, result.facts, result.reached, result.deviceName);
      });
      let merged = collapseDevices(stamped, host);
      const querier = merged.find(
        (device) =>
          isHostAuthed(device.host) &&
          results.some((item) => item.host === device.host && item.reached),
      );
      if (querier) {
        try {
          const peers = await listPeers(querier.host);
          merged = applyPeers(
            merged.filter((device) => device.host === querier.host || kept(device)),
            peers,
            querier.host,
          );
        } catch {
          // Discovery is extra; the connected address still stands.
        }
      } else {
        merged = merged.filter((device) => device.host === host || isHostAuthed(device.host));
      }
      if (get().host !== host) {
        // The user switched devices while this probe ran; its result belongs
        // to the old selection.
        refreshDevicesAgain = true;
        set({ probing: false });
        return;
      }
      const published = publishDevices(get().devices, merged, host);
      const chosen = results.find((item) => item.host === published.host);
      const chosenFacts = holdCaptureIntent(chosen?.facts ?? null);
      set((state) => ({
        devices: published.devices,
        host: published.host,
        probing: false,
        facts: chosenFacts,
        link: chosen ? (chosen.reached ? "up" : "down") : "idle",
        ...captureClockFromFacts(chosenFacts, state),
      }));
    } catch (error) {
      set({ probing: false });
      throw error;
    } finally {
      if (refreshDevicesAgain) {
        refreshDevicesAgain = false;
        void get().refreshDevices();
      }
    }
  },
  clearFacts: () => {
    captureIntent = null;
    set({
      facts: null,
      recordStartedAt: null,
      audioStartedAt: null,
      manifest: null,
      lastOta: null,
      link: "idle",
    });
  },
  setFacts: (facts) =>
    set((state) => {
      const held = holdCaptureIntent(facts);
      return { facts: held, ...captureClockFromFacts(held, state) };
    }),
  patchFacts: (patch) => {
    const facts = get().facts;
    if (!facts) return;
    const next = holdCaptureIntent({ ...facts, ...patch });
    set((state) => ({ facts: next, ...captureClockFromFacts(next, state) }));
  },
  beginRecord: () => {
    captureIntent = { kind: "record", on: true, at: Date.now() };
    set((state) => ({
      facts: state.facts
        ? { ...state.facts, recording: true, recordingAudio: false, captureElapsedS: null }
        : state.facts,
      recordStartedAt: null,
      audioStartedAt: null,
    }));
  },
  endRecord: () => {
    captureIntent = { kind: "record", on: false, at: Date.now() };
    set((state) => ({
      facts: state.facts
        ? { ...state.facts, recording: false, captureElapsedS: null }
        : state.facts,
      recordStartedAt: null,
    }));
  },
  beginAudio: () => {
    captureIntent = { kind: "audio", on: true, at: Date.now() };
    set((state) => ({
      facts: state.facts
        ? { ...state.facts, recordingAudio: true, recording: false, captureElapsedS: null }
        : state.facts,
      recordStartedAt: null,
      audioStartedAt: null,
    }));
  },
  endAudio: () => {
    captureIntent = { kind: "audio", on: false, at: Date.now() };
    set((state) => ({
      facts: state.facts
        ? { ...state.facts, recordingAudio: false, captureElapsedS: null }
        : state.facts,
      audioStartedAt: null,
    }));
  },
  setLastOta: (lastOta) => set({ lastOta }),
}));