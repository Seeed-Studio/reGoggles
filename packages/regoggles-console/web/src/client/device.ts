import { ANONYMOUS_INSTANCE } from "../model/deviceIdentity";
import { looksLikeJpeg } from "../model/media";
import { captureStartArgs, readCameraParams, streamMain } from "../store/cameraParams";
import { readCaptureChoice, recordCams, sessionTof } from "./captureChoice";
import { boardFetch, boardUrl, DeviceHttpError, pageIsLocal } from "./http";
import { authHeader, authSessions } from "./session";

export class DeviceProtocolError extends Error {
  constructor() {
    super("protocolPending");
    this.name = "DeviceProtocolError";
  }
}

export type CaptureAction = "record" | "photo" | "audio" | "speaker";

export interface ImuSample {
  ax: number | null;
  ay: number | null;
  az: number | null;
  gx: number | null;
  gy: number | null;
  gz: number | null;
  temp: number | null;
}

export interface DeviceFacts {
  displayName: string | null;
  model: string | null;
  serial: string | null;
  firmware: string | null;
  firmwareConsistent?: boolean | null;
  firmwareBuild?: string | null;
  firmwareProblems?: string[];
  /** Chips running another firmware than the image ships (`sys.versions`). */
  chipUpdates?: ChipUpdate[];
  batteryPercent: number | null;
  charging: boolean;
  storageUsed: number | null;
  storageTotal: number | null;
  /** Free-space floor from `files.storage` `reserve_mb`, in megabytes. */
  storageReserveMb?: number | null;
  deviceTemp: number | null;
  recording: boolean;
  recordingAudio: boolean;
  /** `capture.status` `elapsed_s` while a session is active. */
  captureElapsedS?: number | null;
  speaker: boolean;
  speakerPaused: boolean;
  speakerFile: string | null;
  lastPhoto: string | null;
  wifiMode: "ap" | "sta" | "none" | null;
  wifiSsid: string | null;
  wifiIp: string | null;
  wifiMac: string | null;
  rssi: number | null;
  camera1: boolean | null;
  camera2: boolean | null;
  imu: boolean | null;
  /** `sys.peripherals` id `tof`. Null until a peripherals list has been read. */
  tof: boolean | null;
  /** `sys.peripherals` id `imu-1`. Null until a peripherals list has been read. */
  imu1: boolean | null;
  /** `sys.peripherals` id `samd21`. Null until a peripherals list has been read. */
  io: boolean | null;
  /** Extension slot state, when the image reports `sys.modules`. */
  slots?: SlotFacts[];
  cpuPercent: number | null;
  load: number | null;
  memUsed: number | null;
  memTotal: number | null;
  imuSample: ImuSample | null;
  imuLive: boolean;
  healthLevel: string | null;
}

export interface WifiStatus {
  mode: "ap" | "sta" | "none";
  ssid: string;
  ip: string;
  rssi: number;
  mac: string;
}

export interface WifiScanNetwork {
  ssid: string;
  rssi: number;
  band: string;
  secure: boolean;
}

export interface DeviceFileChild {
  name: string;
  format: string | null;
  sizeBytes: number;
}

export interface DeviceFile {
  id: string;
  title: string;
  kind: "video" | "photo" | "audio" | "folder" | "data";
  sizeBytes: number;
  sessionId: string | null;
  streamRole: string | null;
  modalityTags: string[];
  children: DeviceFileChild[];
  /** Capture time in milliseconds. Missing clocks stay 0. */
  capturedAt: number;
}

function pending(): Promise<never> {
  return Promise.reject(new DeviceProtocolError());
}

function rejectIfUnwired(response: Response): void {
  if (response.status === 404 || response.status === 405 || response.status === 501) {
    throw new DeviceProtocolError();
  }
}

function envelopeError(body: unknown): string | null {
  if (!body || typeof body !== "object") return null;
  const error = (body as { error?: unknown }).error;
  const message = (body as { message?: unknown }).message;
  if (typeof message === "string" && message) return message;
  if (typeof error === "string" && error) return error;
  return null;
}

function asRecord(value: unknown): Record<string, unknown> | null {
  return value && typeof value === "object" ? (value as Record<string, unknown>) : null;
}

function textOf(value: unknown): string | null {
  return typeof value === "string" && value ? value : null;
}

function numberOf(value: unknown): number | null {
  return typeof value === "number" && Number.isFinite(value) ? value : null;
}

function webrtcPortOf(
  row: Record<string, unknown>,
  cams: unknown[],
  camId: number,
  fallback: number,
): number {
  for (const item of cams) {
    const cam = asRecord(item);
    if (numberOf(cam?.id) !== camId) continue;
    const port = numberOf(cam?.webrtc_port);
    if (port != null) return port;
  }
  if (camId === 0) return numberOf(row.webrtc_port) ?? fallback;
  return fallback;
}

export async function deviceCall(
  host: string,
  object: string,
  method: string,
  args: Record<string, unknown> = {},
): Promise<unknown> {
  const response = await boardFetch(host, "/v1/call", {
    method: "POST",
    headers: { "content-type": "application/json" },
    body: JSON.stringify({ object, method, args }),
  });
  rejectIfUnwired(response);
  const body: unknown = await response.json().catch(() => null);
  if (response.status === 401 || response.status === 403) {
    throw new DeviceHttpError("unauthorized", envelopeError(body) ?? "unauthorized");
  }
  if (!response.ok) {
    throw new DeviceHttpError("rejected", envelopeError(body) ?? String(response.status));
  }
  const row = asRecord(body);
  if (row && typeof row.error === "string") {
    throw new DeviceHttpError("rejected", envelopeError(body) ?? row.error);
  }
  if (row && "result" in row) return row.result;
  return body;
}

/** `sys.info` serial, using a token the glasses already issued on another address. */
export async function readDeviceSerial(host: string, token: string): Promise<string | null> {
  const response = await boardFetch(host, "/v1/call", {
    method: "POST",
    headers: {
      "content-type": "application/json",
      authorization: `Bearer ${token}`,
    },
    body: JSON.stringify({
      object: "regoggles.system",
      method: "sys.info",
      args: {},
    }),
  });
  rejectIfUnwired(response);
  const body: unknown = await response.json().catch(() => null);
  if (!response.ok) return null;
  const row = asRecord(body);
  const result = row && "result" in row ? row.result : body;
  const info = asRecord(result);
  return blankUnknown(textOf(info?.serial) ?? textOf(info?.serial_number));
}

export async function loginDevice(
  host: string,
  username: string,
  password: string,
): Promise<{ token: string; mustChangePassword: boolean }> {
  const raw = await deviceCall(host, "regoggles.auth", "auth.login", {
    user: username,
    password,
  });
  const row = asRecord(raw);
  const token = textOf(row?.token);
  if (!token) throw new DeviceHttpError("badBody");
  return {
    token,
    mustChangePassword: row?.must_change_password === true || row?.must_change_password === 1,
  };
}

export async function logoutDevice(host: string): Promise<void> {
  try {
    await deviceCall(host, "regoggles.auth", "auth.logout", {});
  } catch {
    // Local session is cleared even if the glasses are gone.
  }
}

function blankUnknown(value: string | null): string | null {
  if (!value) return null;
  const text = value.trim();
  if (!text || text.toLowerCase() === "unknown" || text === "-") return null;
  return text;
}

function wifiModeOf(body: Record<string, unknown>): DeviceFacts["wifiMode"] {
  const raw = `${body.mode ?? body.wifi_state ?? ""}`.toLowerCase();
  if (raw.includes("ap")) return "ap";
  if (raw.includes("sta")) return "sta";
  if (raw.includes("none")) return "none";
  return null;
}

function presentOf(value: unknown): boolean {
  return value === true || value === 1 || value === "1";
}

/**
 * State of one extension slot, from `sys.modules` (`5e44173`).
 *
 * `absent` is a real answer, not a missing field: a module can be pulled at any
 * time, and only the power states that mean "something is seated and powered"
 * make its camera / IMU usable.
 */
export type SlotStatus = "absent" | "present_off" | "present_on" | "gpio_fault";

export interface SlotFacts {
  id: number;
  status: SlotStatus;
  /** Whether the slot is currently powered. */
  power: boolean;
  /** The coprocessor's interlock: safe to power on / streaming may start. */
  gateReady: boolean;
  /** True when power was pinned by hand (`sys.module.power`). Firmware sends a bool. */
  manual: boolean;
}

export function slotStatusOf(value: unknown): SlotStatus {
  const raw = `${value ?? ""}`.toLowerCase();
  if (raw === "present_on") return "present_on";
  if (raw === "present_off") return "present_off";
  if (raw === "gpio_fault") return "gpio_fault";
  return "absent";
}

/** True when the slot holds a module that is powered and usable. */
export function slotUsable(slot: SlotFacts | undefined): boolean {
  return slot?.status === "present_on";
}

function slotManualOf(value: unknown): boolean {
  if (value === true || value === 1 || value === "1") return true;
  if (value === false || value === 0 || value === "0" || value == null) return false;
  const text = `${value}`.trim().toLowerCase();
  return text !== "" && text !== "false" && text !== "auto";
}

/** One slot table, or the `{slot: {…}}` wrapper `sys.module.power` returns. */
export function parseSlot(raw: unknown): SlotFacts | null {
  let slot = asRecord(raw);
  const nested = asRecord(slot?.slot);
  if (nested && numberOf(slot?.id) == null) slot = nested;
  const id = numberOf(slot?.id);
  if (id == null) return null;
  return {
    id,
    status: slotStatusOf(slot?.status),
    power: presentOf(slot?.power),
    gateReady: presentOf(slot?.gate_ready),
    manual: slotManualOf(slot?.manual),
  };
}

function parseSlots(raw: unknown): SlotFacts[] {
  const row = asRecord(raw);
  const list = Array.isArray(row?.slots) ? row.slots : [];
  return list.flatMap((item) => {
    const slot = parseSlot(item);
    return slot ? [slot] : [];
  });
}

/**
 * Slot state plus the module presence it implies.
 *
 * Called on every `sys.module.*` event: insertion and removal change both the
 * slot record and what `sys.peripherals` lists, and the two are reported by
 * different daemons, so a page has to re-read both or it keeps showing a
 * removed module.
 */
export async function readModuleState(
  host: string,
): Promise<
  Pick<DeviceFacts, "camera1" | "camera2" | "imu" | "slots"> &
    Partial<Pick<DeviceFacts, "tof" | "io" | "imu1">>
> {
  const slots = await deviceCall(host, "regoggles.system", "sys.modules")
    .then(parseSlots)
    .catch(() => [] as SlotFacts[]);
  let modules: ReturnType<typeof parseModules>;
  try {
    modules = parseModules(
      await deviceCall(host, "regoggles.system", "sys.peripherals"),
    );
  } catch {
    modules = parseModules(
      await deviceCall(host, "regoggles.camera", "camera.list"),
    );
  }
  return { ...modules, slots };
}

function parseModules(
  raw: unknown,
): Pick<DeviceFacts, "camera1" | "camera2" | "imu"> &
  Partial<Pick<DeviceFacts, "tof" | "io" | "imu1">> {
  const row = asRecord(raw);
  const peripherals = Array.isArray(row?.peripherals) ? row.peripherals : null;
  const list = peripherals ?? (Array.isArray(row?.cameras) ? row.cameras : []);
  const cams: boolean[] = [];
  let imu = false;
  let tof = false;
  let io = false;
  let imu1 = false;
  for (const item of list) {
    const part = asRecord(item);
    if (!part) continue;
    const type = `${part.type ?? ""}`;
    const name = `${part.name ?? ""}`.toLowerCase();
    const id = `${part.id ?? ""}`.toLowerCase();
    const present = presentOf(part.present);
    if (id === "tof") tof = tof || present;
    if (id === "samd21") io = io || present;
    if (id === "imu-1" || id === "imu1") imu1 = imu1 || present;
    if (type === "imu" || name.includes("imu")) {
      imu = imu || present;
      continue;
    }
    if (type === "camera" || name.includes("camera") || part.id === 0 || part.id === 1) {
      cams.push(present);
    }
  }
  return {
    camera1: cams[0] ?? null,
    camera2: cams[1] ?? null,
    imu: list.length === 0 ? null : imu,
    // A camera.list fallback has no peripheral ids. Leaving these off keeps a
    // known ToF / IO answer from being wiped by a patch.
    ...(peripherals ? { tof, io, imu1 } : {}),
  };
}

export function factsFrom(payload: unknown): DeviceFacts | null {
  const body = asRecord(payload);
  if (!body) return null;
  return {
    displayName: textOf(body.display_name) ?? textOf(body.model),
    model: textOf(body.model),
    serial: blankUnknown(textOf(body.serial) ?? textOf(body.serial_number)),
    firmware: blankUnknown(textOf(body.fw_version) ?? textOf(body.firmware)),
    batteryPercent: numberOf(body.battery_percent),
    charging: body.charging === true,
    storageUsed: numberOf(body.storage_used),
    storageTotal: numberOf(body.storage_total),
    deviceTemp:
      numberOf(body.cpu) ?? numberOf(body.device_temp) ?? numberOf(body.cpu_temp),
    recording: body.recording === true,
    recordingAudio: body.recording_audio === true,
    speaker: body.speaker === true || body.playing === true,
    speakerPaused: body.paused === true,
    speakerFile: textOf(body.play_file),
    lastPhoto: textOf(body.last_photo),
    wifiMode: wifiModeOf(body),
    wifiSsid: textOf(body.ssid),
    wifiIp: textOf(body.ip),
    wifiMac: textOf(body.mac),
    rssi: numberOf(body.rssi),
    camera1: null,
    camera2: null,
    imu: null,
    tof: null,
    imu1: null,
    io: null,
    cpuPercent: null,
    load: null,
    memUsed: null,
    memTotal: null,
    imuSample: null,
    imuLive: false,
    healthLevel: null,
  };
}

export type ChipTarget = "wq" | "py32" | "samd21";

export interface ChipUpdate {
  target: ChipTarget;
  current: string;
  bundled: string;
}

/** `sys.versions` blocks per chip, and the start of the problem line each one adds. */
const CHIP_BLOCKS: { target: ChipTarget; key: string; version: string; problem: string }[] = [
  { target: "wq", key: "companion", version: "fw", problem: "companion firmware " },
  { target: "py32", key: "py32", version: "fw", problem: "camera-2 bridge firmware " },
  { target: "samd21", key: "samd21", version: "build", problem: "IO module firmware " },
];

export function factsFromVersions(payload: unknown): Partial<DeviceFacts> | null {
  const body = asRecord(payload);
  if (!body) return null;
  const image = asRecord(body.image);
  const problems = Array.isArray(body.problems)
    ? body.problems.map((item) => String(item).trim()).filter(Boolean)
    : [];
  const chipUpdates: ChipUpdate[] = [];
  for (const chip of CHIP_BLOCKS) {
    const row = asRecord(body[chip.key]);
    if (row?.update_available !== true && row?.update_available !== 1) continue;
    const current = textOf(row[chip.version]);
    const bundled = textOf(row.bundled_fw);
    if (current && bundled) chipUpdates.push({ target: chip.target, current, bundled });
  }
  const others = problems.filter(
    (line) => !CHIP_BLOCKS.some((chip) => line.startsWith(chip.problem)),
  );
  return {
    firmware: textOf(image?.version),
    firmwareConsistent:
      typeof body.consistent === "boolean" ? body.consistent || others.length === 0 : null,
    firmwareBuild: textOf(image?.build),
    firmwareProblems: others,
    chipUpdates,
  };
}

export function speakerFactsFrom(payload: unknown): Partial<DeviceFacts> | null {
  const row = asRecord(payload);
  if (!row) return null;
  return {
    speaker: row.playing === true,
    speakerPaused: row.paused === true,
    speakerFile: textOf(row.play_file) ?? textOf(row.play_id),
  };
}

function mergeFacts(base: DeviceFacts | null, extra: DeviceFacts | null): DeviceFacts | null {
  if (!base) return extra;
  if (!extra) return base;
  return {
    displayName: extra.displayName ?? base.displayName,
    model: extra.model ?? base.model,
    serial: extra.serial ?? base.serial,
    firmware: extra.firmware ?? base.firmware,
    firmwareConsistent: extra.firmwareConsistent ?? base.firmwareConsistent,
    firmwareBuild: extra.firmwareBuild ?? base.firmwareBuild,
    firmwareProblems: extra.firmwareProblems ?? base.firmwareProblems,
    chipUpdates: extra.chipUpdates ?? base.chipUpdates,
    batteryPercent: extra.batteryPercent ?? base.batteryPercent,
    charging: extra.charging || base.charging,
    storageUsed: extra.storageUsed ?? base.storageUsed,
    storageTotal: extra.storageTotal ?? base.storageTotal,
    storageReserveMb: extra.storageReserveMb ?? base.storageReserveMb,
    deviceTemp: extra.deviceTemp ?? base.deviceTemp,
    recording: extra.recording || base.recording,
    recordingAudio: extra.recordingAudio || base.recordingAudio,
    speaker: extra.speaker || base.speaker,
    speakerPaused: extra.speakerPaused || base.speakerPaused,
    speakerFile: extra.speakerFile ?? base.speakerFile,
    lastPhoto: extra.lastPhoto ?? base.lastPhoto,
    wifiMode: extra.wifiMode ?? base.wifiMode,
    wifiSsid: extra.wifiSsid ?? base.wifiSsid,
    wifiIp: extra.wifiIp ?? base.wifiIp,
    wifiMac: extra.wifiMac ?? base.wifiMac,
    rssi: extra.rssi ?? base.rssi,
    camera1: extra.camera1 ?? base.camera1,
    camera2: extra.camera2 ?? base.camera2,
    imu: extra.imu ?? base.imu,
    tof: extra.tof ?? base.tof,
    imu1: extra.imu1 ?? base.imu1,
    io: extra.io ?? base.io,
    slots: extra.slots ?? base.slots,
    cpuPercent: extra.cpuPercent ?? base.cpuPercent,
    load: extra.load ?? base.load,
    memUsed: extra.memUsed ?? base.memUsed,
    memTotal: extra.memTotal ?? base.memTotal,
    imuSample: extra.imuSample ?? base.imuSample,
    imuLive: extra.imuLive || base.imuLive,
    healthLevel: extra.healthLevel ?? base.healthLevel,
  };
}

export function factsFromStats(payload: unknown): Partial<DeviceFacts> | null {
  const body = asRecord(payload);
  if (!body) return null;
  const mem = asRecord(body.mem) ?? asRecord(body.mem_kb);
  const loadRaw = body.load;
  const memTotal =
    numberOf(body.mem_total) ??
    (numberOf(body.mem_total_kb) != null ? numberOf(body.mem_total_kb)! * 1024 : null) ??
    numberOf(mem?.total) ??
    (numberOf(mem?.MemTotal) != null ? numberOf(mem?.MemTotal)! * 1024 : null);
  const memAvailable =
    numberOf(body.mem_available_kb) != null ? numberOf(body.mem_available_kb)! * 1024 : null;
  return {
    cpuPercent: numberOf(body.cpu_pct),
    load: numberOf(loadRaw) ?? (Array.isArray(loadRaw) ? numberOf(loadRaw[0]) : null),
    memUsed: numberOf(body.mem_used) ?? numberOf(mem?.used) ??
      (memTotal != null && memAvailable != null ? Math.max(0, memTotal - memAvailable) : null),
    memTotal,
    deviceTemp: numberOf(body.cpu_temp_c) ?? numberOf(body.cpu_temp) ?? numberOf(body.temp),
  };
}

export function parseImuSample(payload: unknown): ImuSample | null {
  const body = asRecord(payload);
  if (!body) return null;
  const sample: ImuSample = {
    ax: numberOf(body.ax),
    ay: numberOf(body.ay),
    az: numberOf(body.az),
    gx: numberOf(body.gx),
    gy: numberOf(body.gy),
    gz: numberOf(body.gz),
    temp: numberOf(body.temp),
  };
  if (sample.ax == null && sample.ay == null && sample.az == null) return null;
  return sample;
}

export async function readImu(host: string): Promise<ImuSample> {
  const sample = parseImuSample(await deviceCall(host, "regoggles.sensor", "sensor.imu.read"));
  if (!sample) throw new DeviceHttpError("badBody", "imu");
  return sample;
}

export async function saveStaProfile(host: string): Promise<unknown> {
  return deviceCall(host, "regoggles.network.wifi", "wifi.sta.save");
}

export async function saveStaNetwork(
  host: string,
  ssid: string,
  psk: string,
): Promise<unknown> {
  return deviceCall(host, "regoggles.network.wifi", "wifi.sta.save", { ssid, psk });
}

export function eventsUrl(host: string, token: string | null): string {
  const query = new URLSearchParams();
  // `sys.module.*` carries the slot hot-plug state (`5e44173`): insertion and
  // removal now happen at runtime on slots 1 and 2, so a page that only polls
  // `/v1/status` shows a stale module until something else happens to refresh.
  query.set(
    "filter",
    "thermal.*,ota.progress,wifi.connected,wifi.disconnected,wifi.connect_failed,wifi.scan.done,wifi.radio,sys.stats,sys.health,sys.name,sys.module.*,capture.state,audio.state,camera.record.*,camera.stream.*,camera.state,sys.factory.reset,bt.state,imu.samples,imu.live,tof.state,ble.overflow,ws.overflow",
  );
  if (token) query.set("token", token);
  if (!pageIsLocal()) {
    const proto = location.protocol === "https:" ? "wss:" : "ws:";
    return `${proto}//${host}/v1/events?${query.toString()}`;
  }
  const proto = location.protocol === "https:" ? "wss:" : "ws:";
  query.set("board", host);
  return `${proto}//${location.host}/v1/events?${query.toString()}`;
}

export function parseBoardEvent(raw: unknown): { name: string; data: Record<string, unknown> } | null {
  let decoded = raw;
  if (typeof raw === "string") {
    try {
      decoded = JSON.parse(raw);
    } catch {
      return null;
    }
  }
  const row = asRecord(decoded);
  const name = textOf(row?.event);
  if (!name) return null;
  const data = asRecord(row?.data) ?? {};
  return { name, data };
}

export async function probeReachable(host: string): Promise<boolean> {
  try {
    await deviceCall(host, "regoggles.system", "sys.info");
    return true;
  } catch (error) {
    if (error instanceof DeviceHttpError && (error.code === "unauthorized" || error.code === "mustChange")) {
      return true;
    }
    return false;
  }
}

function storageFromSysstat(payload: unknown): { used: number | null; total: number | null } {
  const rows = asRecord(payload)?.storage;
  if (!Array.isArray(rows) || rows.length === 0) return { used: null, total: null };
  const preferred =
    rows.find((row) => asRecord(row)?.mount === "/mnt/UDISK") ??
    rows.find((row) => asRecord(row)?.mount === "/data") ??
    rows.find((row) => asRecord(row)?.mount === "/") ??
    rows[0];
  const mount = asRecord(preferred);
  const total = numberOf(mount?.total);
  const free = numberOf(mount?.free);
  if (total == null) return { used: null, total: null };
  return { used: free == null ? null : Math.max(0, total - free), total };
}

function storageFromLibrary(
  storage: unknown,
  recordings: unknown,
): { used: number | null; total: number | null; reserveMb: number | null } {
  const rec = asRecord(recordings);
  const store = asRecord(storage);
  const used = numberOf(rec?.used_bytes);
  const freeMb = numberOf(rec?.free_mb) ?? numberOf(store?.free_mb);
  const reserveMb = numberOf(store?.reserve_mb);
  if (used == null || freeMb == null || freeMb < 0) {
    return { used: null, total: null, reserveMb };
  }
  const free = freeMb * 1024 * 1024;
  return { used, total: used + free, reserveMb };
}

const clockSynced = new Set<string>();

export async function syncDeviceClock(host: string): Promise<void> {
  if (clockSynced.has(host)) return;
  const epochMs = Date.now();
  if (epochMs < 1_000_000_000_000) return;
  await deviceCall(host, "regoggles.system", "sys.time.set", { epoch_ms: epochMs });
  clockSynced.add(host);
}

export async function readStatus(host: string): Promise<DeviceFacts | null> {
  const info = factsFrom(await deviceCall(host, "regoggles.system", "sys.info"));
  let temp: DeviceFacts | null = null;
  try {
    temp = factsFrom(await deviceCall(host, "regoggles.system", "sys.temp"));
  } catch {
    // Temperature is optional on a half-started board.
  }
  let wifi: DeviceFacts | null = null;
  try {
    wifi = factsFrom(await deviceCall(host, "regoggles.network.wifi", "wifi.status"));
  } catch {
    // Wi-Fi status can be none while USB is up.
  }
  let facts = mergeFacts(mergeFacts(info, temp), wifi);
  try {
    const modules = parseModules(
      await deviceCall(host, "regoggles.system", "sys.peripherals"),
    );
    if (facts) facts = { ...facts, ...modules };
  } catch {
    try {
      const modules = parseModules(
        await deviceCall(host, "regoggles.camera", "camera.list"),
      );
      if (facts) facts = { ...facts, ...modules };
    } catch {
      // Module presence is optional on a half-started board.
    }
  }
  try {
    const slots = parseSlots(await deviceCall(host, "regoggles.system", "sys.modules"));
    if (facts && slots.length > 0) facts = { ...facts, slots };
  } catch {
    // Slot state needs a recent image; presence above is the fallback.
  }
  try {
    const recordings = await listRecordingsRaw(host).catch(() => null);
    const filesStorage = await readFilesStorage(host).catch(() => null);
    const library = storageFromLibrary(filesStorage, recordings);
    if (facts && (library.total != null || library.reserveMb != null)) {
      facts = {
        ...facts,
        storageUsed: library.used ?? facts.storageUsed,
        storageTotal: library.total ?? facts.storageTotal,
        storageReserveMb: library.reserveMb ?? facts.storageReserveMb,
      };
    }
  } catch {
    // Recordings storage is extra.
  }
  try {
    const stats = await deviceCall(host, "regoggles.system", "sys.stats");
    const storage = storageFromSysstat(stats);
    const live = factsFromStats(stats);
    if (facts && storage.total != null && facts.storageTotal == null) {
      facts = {
        ...facts,
        storageUsed: storage.used ?? facts.storageUsed,
        storageTotal: storage.total,
      };
    }
    if (facts && live) {
      facts = {
        ...facts,
        cpuPercent: live.cpuPercent ?? facts.cpuPercent,
        load: live.load ?? facts.load,
        memUsed: live.memUsed ?? facts.memUsed,
        memTotal: live.memTotal ?? facts.memTotal,
        deviceTemp: live.deviceTemp ?? facts.deviceTemp,
      };
    }
  } catch {
    // sys.stats is extra; sys.info is enough to show the pair.
  }
  try {
    const versions = factsFromVersions(
      await deviceCall(host, "regoggles.system", "sys.versions"),
    );
    if (facts && versions) {
      facts = {
        ...facts,
        ...versions,
        firmware: versions.firmware ?? facts.firmware,
      };
    }
  } catch {
    // sys.versions needs a recent image; sys.info is enough to show the pair.
  }
  try {
    await syncDeviceClock(host);
  } catch {
    // AP mode has no NTP; phone/PC clock is best-effort.
  }
  try {
    const health = await readHealth(host);
    if (facts && health) facts = { ...facts, healthLevel: health };
  } catch {
    // Health is extra.
  }
  try {
    const speaker = await readAudioStatus(host);
    if (facts) facts = { ...facts, ...speaker };
  } catch {
    // Speaker status is extra.
  }
  try {
    const live = await readCaptureStatus(host);
    if (facts) {
      facts = {
        ...facts,
        recording: live.recording,
        recordingAudio: live.recordingAudio,
        captureElapsedS:
          live.recording || live.recordingAudio ? live.elapsedS : null,
      };
    }
  } catch {
    // Capture session is optional until the first record.
  }
  return facts;
}

export interface LanPeer {
  host: string;
  name: string;
  model: string | null;
  /** mDNS instance, `reGoggles-` plus the first 8 characters of the serial. */
  instance: string | null;
  live: boolean;
}

function peersFrom(raw: unknown, live: boolean): LanPeer[] {
  const row = asRecord(raw);
  const list = Array.isArray(raw)
    ? raw
    : Array.isArray(row?.devices)
      ? (row?.devices as unknown[])
      : [];
  return list.flatMap((item) => {
    const peer = asRecord(item);
    if (!peer) return [];
    const ip = textOf(peer.ip);
    const instance = textOf(peer.instance);
    if (!ip || !instance) return [];
    return [
      {
        host: ip,
        name: instance,
        model: textOf(peer.model),
        instance,
        live,
      },
    ];
  });
}

/**
 * Other glasses this one can see. `discovery.list` is the live mDNS browse
 * (about 3s, 409 if one is already running). `discovery.known` is the ledger
 * on the glasses, keyed by instance, with the latest IP filled in.
 * A live row replaces the ledger row for the same instance.
 */
export async function listPeers(host: string): Promise<LanPeer[]> {
  const known = await deviceCall(host, "regoggles.discovery", "discovery.known")
    .then((raw) => peersFrom(raw, false))
    .catch(() => [] as LanPeer[]);
  let live: LanPeer[] = [];
  try {
    live = peersFrom(await deviceCall(host, "regoggles.discovery", "discovery.list"), true);
  } catch {
    // 409 while a browse is already running, or an image without the method.
  }
  const byInstance = new Map<string, LanPeer>();
  const put = (peer: LanPeer) => {
    const instance = peer.instance?.trim() ?? "";
    if (!instance || instance.toLowerCase() === ANONYMOUS_INSTANCE.toLowerCase()) return;
    const key = instance.toLowerCase();
    const previous = byInstance.get(key);
    if (!previous || peer.live) byInstance.set(key, peer);
  };
  for (const peer of known) put(peer);
  for (const peer of live) put(peer);
  const byHost = new Map<string, LanPeer>();
  for (const peer of byInstance.values()) {
    const previous = byHost.get(peer.host);
    if (!previous || (peer.live && !previous.live)) byHost.set(peer.host, peer);
  }
  return [...byHost.values()];
}

export async function verifyDeviceLogin(
  host: string,
  username: string,
  password: string,
): Promise<{ token: string; mustChangePassword: boolean }> {
  return loginDevice(host, username, password);
}

export async function readWifiStatus(host: string): Promise<WifiStatus> {
  const row = asRecord(await deviceCall(host, "regoggles.network.wifi", "wifi.status")) ?? {};
  const mode = row.mode === "sta" || row.mode === "ap" ? row.mode : "none";
  return {
    mode,
    ssid: textOf(row.ssid) ?? "",
    ip: textOf(row.ip) ?? "",
    rssi: numberOf(row.rssi) ?? 0,
    mac: textOf(row.mac) ?? "",
  };
}

function networksFromScan(raw: unknown): WifiScanNetwork[] {
  const list = scanRows(raw);
  return list.flatMap((item) => {
    const row = asRecord(item);
    if (!row) return [];
    const ssid = textOf(row.ssid) ?? textOf(row.s) ?? "";
    if (!ssid) return [];
    return [
      {
        ssid,
        rssi: numberOf(row.rssi) ?? numberOf(row.r) ?? 0,
        band: textOf(row.band) ?? textOf(row.b) ?? "",
        secure: isSecure(row.secure ?? row.e),
      },
    ];
  });
}

export async function scanWifi(host: string): Promise<WifiScanNetwork[]> {
  const cached = await deviceCall(host, "regoggles.network.wifi", "wifi.scan.results").catch(
    () => null,
  );
  try {
    await deviceCall(host, "regoggles.network.wifi", "wifi.scan");
  } catch (error) {
    const listed = networksFromScan(cached);
    if (listed.length) return listed;
    throw error;
  }
  for (let i = 0; i < 40; i += 1) {
    const raw = await deviceCall(host, "regoggles.network.wifi", "wifi.scan.results");
    const row = asRecord(raw);
    const scanning = row?.scanning === true || row?.scanning === 1;
    const listed = networksFromScan(raw);
    if (!scanning && (listed.length > 0 || row?.scanned === true || row?.scanned === 1)) {
      return listed;
    }
    await new Promise((resolve) => window.setTimeout(resolve, 400));
  }
  return networksFromScan(
    await deviceCall(host, "regoggles.network.wifi", "wifi.scan.results"),
  );
}

export async function startWifiAp(
  host: string,
  args: { ssid?: string; psk?: string } = {},
): Promise<unknown> {
  return deviceCall(host, "regoggles.network.wifi", "wifi.ap.start", args);
}

export async function stopWifiAp(host: string): Promise<unknown> {
  return deviceCall(host, "regoggles.network.wifi", "wifi.ap.stop");
}

export async function requestWifiSta(
  host: string,
  ssid: string,
  psk?: string,
): Promise<unknown> {
  return deviceCall(host, "regoggles.network.wifi", "wifi.sta.connect", {
    ssid,
    ...(psk && psk.length > 0 ? { psk } : {}),
  });
}

export async function connectWifiSta(
  host: string,
  ssid: string,
  psk?: string,
): Promise<unknown> {
  const accepted = await requestWifiSta(host, ssid, psk);
  await waitUntilStaConnected(host, ssid);
  return accepted;
}

export async function waitUntilReachable(host: string, withinMs = 20000): Promise<boolean> {
  const deadline = Date.now() + withinMs;
  while (Date.now() < deadline) {
    if (await probeReachable(host).catch(() => false)) return true;
    await new Promise((resolve) => window.setTimeout(resolve, 1000));
  }
  return false;
}

export async function waitUntilStaConnected(host: string, ssid: string): Promise<WifiStatus> {
  const deadline = Date.now() + 45000;
  let sawUnreachable = false;
  while (Date.now() < deadline) {
    try {
      const live = await readWifiStatus(host);
      if (live.mode === "sta" && live.ssid === ssid && live.ip) return live;
    } catch (error) {
      if (error instanceof DeviceHttpError && error.code === "unreachable") {
        sawUnreachable = true;
      } else {
        throw error;
      }
    }
    await new Promise((resolve) => window.setTimeout(resolve, 1000));
  }
  if (sawUnreachable) throw new DeviceHttpError("unreachable", host);
  throw new DeviceHttpError("rejected", "sta connect timed out");
}

export async function disconnectWifiSta(host: string): Promise<unknown> {
  return deviceCall(host, "regoggles.network.wifi", "wifi.sta.disconnect");
}

export async function waitUntilApDown(host: string): Promise<void> {
  for (let attempt = 0; attempt < 16; attempt += 1) {
    const live = await readWifiStatus(host).catch(() => null);
    if (!live || live.mode !== "ap") {
      await new Promise((resolve) => window.setTimeout(resolve, 2000));
      return;
    }
    await new Promise((resolve) => window.setTimeout(resolve, 400));
  }
}

export async function waitUntilStaDown(host: string): Promise<void> {
  for (let attempt = 0; attempt < 16; attempt += 1) {
    const live = await readWifiStatus(host).catch(() => null);
    if (!live || live.mode !== "sta") return;
    await new Promise((resolve) => window.setTimeout(resolve, 400));
  }
}

export async function readWifiRadio(host: string): Promise<boolean> {
  const row = asRecord(await deviceCall(host, "regoggles.network.wifi", "wifi.radio"));
  return row?.on === true || row?.on === 1;
}

export async function setWifiRadio(host: string, on: boolean): Promise<boolean> {
  const row = asRecord(
    await deviceCall(host, "regoggles.network.wifi", "wifi.radio", {
      on,
      ...(on ? {} : { restore_s: 30 }),
    }),
  );
  return row?.on === true || row?.on === 1;
}

export interface StaProfile {
  ssid: string;
  secure: string;
  connected: boolean;
}

export async function listStaProfiles(host: string): Promise<StaProfile[]> {
  const raw = await deviceCall(host, "regoggles.network.wifi", "wifi.sta.list");
  return scanRows(raw).flatMap((item) => {
    const row = asRecord(item);
    const ssid = textOf(row?.ssid);
    if (!ssid) return [];
    return [
      {
        ssid,
        secure: textOf(row?.secure) ?? "",
        connected: row?.connected === true || row?.connected === 1,
      },
    ];
  });
}

export async function forgetStaProfile(host: string, ssid: string): Promise<unknown> {
  return deviceCall(host, "regoggles.network.wifi", "wifi.sta.forget", { ssid });
}

export async function restoreStaProfiles(host: string): Promise<unknown> {
  return deviceCall(host, "regoggles.network.wifi", "wifi.sta.restore");
}

export async function readSsh(host: string): Promise<boolean> {
  const row = asRecord(await deviceCall(host, "regoggles.system", "sys.ssh"));
  return row?.enabled === true || row?.enabled === 1;
}

export async function setSsh(host: string, enabled: boolean): Promise<boolean> {
  const row = asRecord(
    await deviceCall(host, "regoggles.system", "sys.ssh", { enabled }),
  );
  return row?.enabled === true || row?.enabled === 1;
}

/** Hostname charset for `sys.name.set`. Empty is the firmware reset token. */
export function isDeviceHostname(name: string): boolean {
  if (name === "") return true;
  if (name.length > 63) return false;
  return /^[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?$/.test(name);
}

export interface DeviceNameInfo {
  name: string;
  custom: boolean;
  hostname: string;
  changed: boolean;
}

export function parseDeviceName(raw: unknown): DeviceNameInfo | null {
  const row = asRecord(raw);
  const name = textOf(row?.name);
  if (!name) return null;
  return {
    name,
    custom: row?.custom === true,
    hostname: textOf(row?.hostname) ?? name,
    changed: row?.changed === true,
  };
}

export async function readDeviceName(host: string): Promise<DeviceNameInfo> {
  const info = parseDeviceName(await deviceCall(host, "regoggles.system", "sys.name"));
  if (!info) throw new DeviceHttpError("badBody", "sys.name");
  return info;
}

/** Empty [name] restores `reGoggles-<serial8>`. */
export async function setDeviceName(host: string, name: string): Promise<DeviceNameInfo> {
  const info = parseDeviceName(
    await deviceCall(host, "regoggles.system", "sys.name.set", { name }),
  );
  if (!info) throw new DeviceHttpError("badBody", "sys.name.set");
  return info;
}

/**
 * USB port mode. One gadget at a time (the controller has
 * four bulk endpoints; NCM needs three and adb two), so turning debug on takes
 * the USB network away and vice versa.
 */
export interface UsbMode {
  mode: "ncm" | "adb";
  /** The glasses' address on usb0 while in `ncm` mode. */
  ip: string;
  /** The address the USB host is given while in `ncm` mode. */
  hostIp: string;
  /** True when this call actually flipped the mode. */
  changed: boolean;
}

export async function readUsbMode(host: string): Promise<UsbMode> {
  const row = asRecord(await deviceCall(host, "regoggles.system", "sys.usb.mode"));
  return {
    mode: row?.mode === "adb" ? "adb" : "ncm",
    ip: textOf(row?.ip) ?? "192.168.9.1",
    hostIp: textOf(row?.host_ip) ?? "192.168.9.2",
    changed: row?.changed === true,
  };
}

/**
 * Flip the USB gadget mode.
 *
 * The board answers *before* it re-enumerates USB (`usbmode.c` starts
 * `usb-mode.sh` detached), so this resolves while the change is still landing:
 * if the page came in over the cable, its own connection drops seconds later
 * and only comes back at the new mode — and `adb` has no network at all, so
 * there is no page to come back to.
 */
export async function setUsbMode(host: string, mode: "ncm" | "adb"): Promise<UsbMode> {
  const row = asRecord(
    await deviceCall(host, "regoggles.system", "sys.usb.mode", { mode }),
  );
  return {
    mode: row?.mode === "adb" ? "adb" : "ncm",
    ip: textOf(row?.ip) ?? "192.168.9.1",
    hostIp: textOf(row?.host_ip) ?? "192.168.9.2",
    changed: row?.changed === true,
  };
}

export async function rebootDevice(host: string): Promise<unknown> {
  return deviceCall(host, "regoggles.system", "sys.reboot");
}

/**
 * Pin a slot's power by hand (`sys.module.power`).
 *
 * Only useful as a recovery: `auto` is the normal state and the coprocessor
 * powers a seated module itself. `on` on an empty slot is rejected with 409,
 * which is why the UI only offers this while a module is actually seated.
 */
export async function setModulePower(
  host: string,
  slot: number,
  action: "off" | "on" | "auto",
): Promise<SlotFacts> {
  const row = asRecord(
    await deviceCall(host, "regoggles.system", "sys.module.power", { slot, action }),
  );
  const parsed = parseSlot(row);
  if (!parsed) throw new DeviceHttpError("badBody", "sys.module.power");
  return parsed;
}

export async function factoryResetDevice(host: string): Promise<"sent" | "local"> {
  try {
    await deviceCall(host, "regoggles.system", "sys.factory.reset", {
      confirm: true,
      keep_wifi: true,
    });
    return "sent";
  } catch (error) {
    if (error instanceof DeviceHttpError && error.code === "unreachable") {
      await logoutDevice(host).catch(() => undefined);
      return "local";
    }
    throw error;
  }
}

export interface DeviceLed {
  name: string;
  on: boolean;
  trigger: string | null;
}

export async function listLeds(host: string): Promise<DeviceLed[]> {
  const row = asRecord(await deviceCall(host, "regoggles.system", "sys.led.list"));
  const list = Array.isArray(row?.leds) ? row.leds : [];
  return list.flatMap((item) => {
    const led = asRecord(item);
    const name = textOf(led?.name);
    if (!name) return [];
    return [
      {
        name,
        on: led?.on === true || led?.on === 1,
        trigger: textOf(led?.trigger),
      },
    ];
  });
}

export async function setLed(
  host: string,
  args: { state: "on" | "off" | "blink" | "heartbeat"; led?: string },
): Promise<unknown> {
  const { led, ...rest } = args;
  return deviceCall(host, "regoggles.system", "sys.led.set", {
    ...rest,
    ...(led ? { name: led } : {}),
  });
}

export interface CameraMain {
  w: number;
  h: number;
  fps: number;
  bitrate: number;
}

export interface CameraLive {
  running: boolean;
  sessionId: string | null;
  viewCam: number;
  webrtcPort0: number;
  webrtcPort1: number;
  webrtc0: boolean;
  webrtc1: boolean;
  rtspPort: number;
  rtspPath: string;
  width: number | null;
  height: number | null;
  fps: number | null;
  bitrate: number | null;
  /** Firmware webrtc/VENC is H.264. Status has no codec field yet. */
  codec: string | null;
  /** Per-cam `main` from `camera.status`. Idle cams are omitted. */
  mains: Partial<Record<0 | 1, CameraMain>>;
  activeCams: number[];
  recording: boolean;
  recordId: string | null;
  hflip0: boolean;
  vflip0: boolean;
  hflip1: boolean;
  vflip1: boolean;
}

function cameraMainOf(cam: Record<string, unknown> | null): CameraMain | undefined {
  const main = asRecord(cam?.main);
  const w = numberOf(main?.w);
  const h = numberOf(main?.h);
  if (w == null || h == null) return undefined;
  return {
    w,
    h,
    fps: numberOf(main?.fps) ?? 30,
    bitrate: numberOf(main?.bitrate) ?? 4_000_000,
  };
}

function parseCameraLive(raw: unknown, viewCam: number): CameraLive {
  const row = asRecord(raw) ?? {};
  const cams = Array.isArray(row.cams) ? row.cams : [];
  const parsedCams = cams.map((item) => asRecord(item));
  const mains: Partial<Record<0 | 1, CameraMain>> = {};
  for (const cam of parsedCams) {
    const id = numberOf(cam?.id);
    const main = cameraMainOf(cam);
    if ((id === 0 || id === 1) && main) mains[id] = main;
  }
  const match = parsedCams.find((cam) => numberOf(cam?.id) === viewCam);
  const main = mains[viewCam === 1 ? 1 : 0] ?? cameraMainOf(match ?? null);
  const activeCams = parsedCams.flatMap((cam) => {
    if (!presentOf(cam?.active)) return [];
    const id = numberOf(cam?.id);
    return id == null ? [] : [id];
  });
  const dual = viewCam === 1 || activeCams.length > 1;
  const webrtcPort0 = webrtcPortOf(row, cams, 0, 8090);
  const webrtcPort1 = webrtcPortOf(row, cams, 1, 8091);
  const webrtc0 = parsedCams.some(
    (cam) => numberOf(cam?.id) === 0 && presentOf(cam?.active) && presentOf(cam?.webrtc),
  );
  const webrtc1 = parsedCams.some(
    (cam) => numberOf(cam?.id) === 1 && presentOf(cam?.active) && presentOf(cam?.webrtc),
  );
  const rec = asRecord(row.record);
  const camFlag = (id: number, key: string) =>
    parsedCams.some((cam) => numberOf(cam?.id) === id && presentOf(cam?.[key]));
  return {
    running: row.running === true,
    sessionId: textOf(row.session_id),
    viewCam,
    webrtcPort0,
    webrtcPort1,
    webrtc0,
    webrtc1,
    rtspPort: dual
      ? (numberOf(row.rtsp_port1) ?? 8555)
      : (numberOf(row.rtsp_port) ?? 8554),
    rtspPath: viewCam === 1 ? "ch1" : "ch0",
    width: main?.w ?? null,
    height: main?.h ?? null,
    fps: main?.fps ?? null,
    bitrate: main?.bitrate ?? null,
    codec: main ? "H.264" : null,
    mains,
    activeCams,
    recording: rec != null,
    recordId: textOf(rec?.id),
    hflip0: camFlag(0, "hflip"),
    vflip0: camFlag(0, "vflip"),
    hflip1: camFlag(1, "hflip"),
    vflip1: camFlag(1, "vflip"),
  };
}

export async function readCameraStatus(host: string, viewCam = 0): Promise<CameraLive> {
  return parseCameraLive(await deviceCall(host, "regoggles.camera", "camera.status"), viewCam);
}

export function cameraFlipCode(live: CameraLive | null, cam: number): number {
  if (!live) return 0;
  const hflip = cam === 1 ? live.hflip1 : live.hflip0;
  const vflip = cam === 1 ? live.vflip1 : live.vflip0;
  return (hflip ? 1 : 0) | (vflip ? 2 : 0);
}

export async function setCameraFlip(
  host: string,
  args: { cam: number; hflip: boolean; vflip: boolean; viewCam?: number },
): Promise<CameraLive> {
  await deviceCall(host, "regoggles.camera", "camera.flip.set", {
    cam: args.cam,
    hflip: args.hflip,
    vflip: args.vflip,
  });
  return readCameraStatus(host, args.viewCam ?? args.cam);
}

export async function startCameraStream(
  host: string,
  args: { cams: number[]; main?: CameraMain; name?: string; viewCam?: number },
): Promise<CameraLive> {
  const startCam = args.cams.length > 1 ? 0 : (args.cams[0] ?? 0);
  const viewCam = args.viewCam ?? (args.cams.length > 1 ? 0 : startCam);
  await deviceCall(host, "regoggles.camera", "camera.stream.start", {
    ...(args.cams.length > 1 ? { cams: args.cams } : { cam: startCam }),
    ...(args.main ? { main: args.main } : {}),
    sinks: ["webrtc"],
    // Dual process already names the legs ch0/ch1. Sending "ch0" here
    // would rename camera 2 as well.
    ...(args.cams.length > 1
      ? {}
      : { name: args.name ?? (startCam === 1 ? "ch1" : "ch0") }),
  });
  return readCameraStatus(host, viewCam);
}

const dualStarts = new Map<string, { view: 0 | 1; main: CameraMain }>();

/** The last dual start from this page. `camera.status` cannot say which tab
 * started the shared main, so only this page knows when it was Camera 2's. */
export function lastDualStart(host: string): { view: 0 | 1; main: CameraMain } | null {
  return dualStarts.get(host) ?? null;
}

/** Dual firmware runs both legs in one process; mixed sizes time out and
 * crash on stop. Dual sends the viewed camera's `main` to both legs. */
export async function startCameraStreamMains(
  host: string,
  args: {
    cams: number[];
    mains: Partial<Record<0 | 1, CameraMain>>;
    viewCam?: number;
  },
): Promise<CameraLive> {
  const viewCam =
    args.viewCam ?? (args.cams.length > 1 ? 0 : (args.cams[0] ?? 0));
  const dual = args.cams.includes(0) && args.cams.includes(1);
  if (!dual) {
    const cam = (args.cams[0] ?? 0) === 1 ? 1 : 0;
    return startCameraStream(host, {
      cams: args.cams,
      main: args.mains[cam] ?? args.mains[0],
      viewCam,
    });
  }
  const main = viewCam === 1 ? (args.mains[1] ?? args.mains[0]) : (args.mains[0] ?? args.mains[1]);
  const live = await startCameraStream(host, { cams: [0, 1], main, viewCam });
  if (main) dualStarts.set(host, { view: viewCam === 1 ? 1 : 0, main });
  return live;
}

export async function applyCameraStreamMain(
  host: string,
  main: CameraMain | undefined,
  cams: number[] = [0],
  viewCam?: number,
): Promise<{ live: CameraLive; applied: boolean }> {
  const view = viewCam ?? cams[0] ?? 0;
  const live = await readCameraStatus(host, view);
  const capture = await readCaptureStatus(host).catch(() => null);
  if (!main || capture?.recording || live.recording || !live.running) {
    return { live, applied: false };
  }
  return {
    live: await startCameraStream(host, { cams, main, viewCam: view }),
    applied: true,
  };
}

export async function applyCameraStreamMains(
  host: string,
  mains: Partial<Record<0 | 1, CameraMain>>,
  viewCam = 0,
): Promise<{ live: CameraLive; applied: boolean }> {
  const live = await readCameraStatus(host, viewCam);
  const capture = await readCaptureStatus(host).catch(() => null);
  if (capture?.recording || live.recording || !live.running) {
    return { live, applied: false };
  }
  const view = live.viewCam === 1 ? 1 : 0;
  const dual = live.activeCams.includes(0) && live.activeCams.includes(1);
  // Camera 2 always runs in the dual process, even if only Camera 1 was up.
  const cams = dual || live.activeCams.includes(1) || view === 1 ? [0, 1] : [0];
  if (!mains[0] && !mains[1]) return { live, applied: false };
  return {
    live: await startCameraStreamMains(host, { cams, mains, viewCam: live.viewCam }),
    applied: true,
  };
}

export async function stopCameraStream(host: string, cam = -1): Promise<unknown> {
  try {
    return await deviceCall(host, "regoggles.camera", "camera.stream.stop", { cam });
  } catch (error) {
    // Firmware returns 404 when nothing is running.
    if (error instanceof DeviceHttpError && error.detail.includes("404")) return null;
    throw error;
  }
}

async function readJson(host: string, path: string, init?: RequestInit): Promise<unknown> {
  const response = await boardFetch(host, path, init);
  rejectIfUnwired(response);
  const body: unknown = await response.json().catch(() => null);
  if (response.status === 401 || response.status === 403) {
    throw new DeviceHttpError("unauthorized", envelopeError(body) ?? "unauthorized");
  }
  if (!response.ok) {
    throw new DeviceHttpError("rejected", envelopeError(body) ?? String(response.status));
  }
  return body;
}

async function factsAfterCapture(
  host: string,
  patch: { recording?: boolean; recordingAudio?: boolean },
): Promise<DeviceFacts | null> {
  const [facts, live] = await Promise.all([
    readStatus(host).catch(() => null),
    readCaptureStatus(host).catch(() => null),
  ]);
  if (!facts) return null;
  const recording = live?.recording ?? patch.recording ?? facts.recording;
  const recordingAudio = live?.recordingAudio ?? patch.recordingAudio ?? facts.recordingAudio;
  return {
    ...facts,
    recording,
    recordingAudio,
    ...(typeof live?.elapsedS === "number" ? { captureElapsedS: live.elapsedS } : {}),
  };
}

function captureVideoTypes(
  cams: number[],
  extra: { imu?: boolean; imu1?: boolean; tof?: boolean } = {},
): string[] {
  const types: string[] = [];
  if (cams.includes(0)) types.push("video0");
  if (cams.includes(1)) types.push("video1");
  types.push("audio");
  if (extra.imu !== false) {
    types.push("imu0");
    if (extra.imu1) types.push("imu1");
  }
  // ToF and the external camera share one MIPI path.
  if (extra.tof && !types.includes("video1")) types.push("tof");
  return types;
}

function captureTypesOf(raw: unknown): string[] {
  const row = asRecord(raw);
  return Array.isArray(row?.types)
    ? row.types.flatMap((item) => {
        const value = String(item ?? "").trim();
        return value ? [value] : [];
      })
    : [];
}

function asFlag(raw: unknown): boolean {
  return raw === true || raw === 1 || raw === "1";
}

function parseCaptureLive(raw: unknown): {
  recording: boolean;
  recordingAudio: boolean;
  id: string | null;
  elapsedS: number | null;
} {
  const row = asRecord(raw);
  const types = captureTypesOf(row);
  const state = (textOf(row?.state) ?? "").trim().toLowerCase();
  const active =
    asFlag(row?.active) || state === "starting" || state === "recording";
  const hasVideo = types.includes("video0") || types.includes("video1");
  return {
    recording: active && hasVideo,
    recordingAudio: active && types.includes("audio") && !hasVideo,
    id: textOf(row?.id),
    elapsedS: numberOf(row?.elapsed_s),
  };
}

export async function readCaptureStatus(host: string): Promise<{
  recording: boolean;
  recordingAudio: boolean;
  id: string | null;
  elapsedS: number | null;
}> {
  return parseCaptureLive(await deviceCall(host, "regoggles.capture", "capture.status"));
}

export async function startAudioCapture(host: string): Promise<unknown> {
  return deviceCall(
    host,
    "regoggles.capture",
    "capture.start",
    captureStartArgs(readCameraParams(host), ["audio"]),
  );
}

export async function stopCapture(host: string): Promise<void> {
  return captureStop(host);
}

async function captureStop(host: string): Promise<void> {
  try {
    await deviceCall(host, "regoggles.capture", "capture.stop");
  } catch (error) {
    if (error instanceof DeviceHttpError && error.detail.includes("404")) return;
    throw error;
  }
}

export async function startCameraRecord(
  host: string,
  cams: number[] = [0],
  tracks: { imu1?: boolean; tofPresent?: boolean } = {},
): Promise<unknown> {
  const choice = readCameraParams(host);
  const picked = recordCams(host, cams);
  if (picked.length === 0) throw new DeviceHttpError("rejected", "no camera chosen");
  const tof = sessionTof(host, cams, tracks.tofPresent === true).record;
  return deviceCall(
    host,
    "regoggles.capture",
    "capture.start",
    captureStartArgs(
      choice,
      captureVideoTypes(picked, {
        imu: readCaptureChoice(host).imu,
        imu1: tracks.imu1 === true,
        tof,
      }),
      streamMain({ ...choice, saved: true }, picked[0]),
    ),
  );
}

export async function takePhoto(host: string, cam = 0): Promise<{ id: string; file: string }> {
  const raw = await deviceCall(host, "regoggles.camera", "camera.photo.capture", { cam });
  const row = asRecord(raw);
  const file = typeof row?.file === "string" ? row.file.trim() : "";
  if (!file) throw new DeviceHttpError("rejected", "photo failed");
  return { id: typeof row?.id === "string" ? row.id : "", file };
}

export async function stopCameraRecord(host: string): Promise<unknown> {
  await captureStop(host);
  return readCaptureStatus(host);
}

export async function requestCapture(
  host: string,
  action: CaptureAction,
  cams: number[] = [0],
  liveHint?: { recording?: boolean; recordingAudio?: boolean },
  tracks: { imu1?: boolean; tofPresent?: boolean } = {},
): Promise<DeviceFacts | null> {
  if (action === "photo" || action === "speaker") return pending();
  const live = await readCaptureStatus(host).catch(() => ({
    recording: liveHint?.recording === true,
    recordingAudio: liveHint?.recordingAudio === true,
    id: null,
    elapsedS: null,
  }));
  if (action === "record") {
    // Branch from the click (was recording → stop), not a stale capture.status.
    const stopping = liveHint?.recording === true;
    if (stopping) await captureStop(host);
    else if (live.recording || live.recordingAudio || liveHint?.recordingAudio) {
      throw new DeviceHttpError("rejected", "capture busy");
    } else await startCameraRecord(host, cams, tracks);
    return factsAfterCapture(host, {
      recording: stopping ? false : true,
      recordingAudio: false,
    });
  }
  if (action !== "audio") return pending();
  const stoppingAudio = liveHint?.recordingAudio === true;
  if (stoppingAudio) await captureStop(host);
  else if (live.recording || live.recordingAudio || liveHint?.recording) {
    throw new DeviceHttpError("rejected", "capture busy");
  } else {
    const choice = readCameraParams(host);
    await deviceCall(
      host,
      "regoggles.capture",
      "capture.start",
      captureStartArgs(choice, ["audio"]),
    );
  }
  return factsAfterCapture(host, {
    recording: false,
    recordingAudio: !stoppingAudio,
  });
}

let filesFromAudio = false;
let filesFromRecordings = false;

export function splitRecordingFileId(id: string): [string, string] | null {
  const cut = id.indexOf("/");
  if (cut <= 0 || cut === id.length - 1) return null;
  return [id.slice(0, cut), id.slice(cut + 1)];
}

function isSessionThumb(name: string): boolean {
  const slash = name.lastIndexOf("/");
  const base = (slash >= 0 ? name.slice(slash + 1) : name).toLowerCase();
  return base === "thumb.jpg";
}

function kindOfRecording(name: string): DeviceFile["kind"] | null {
  if (isSessionThumb(name)) return null;
  const ext = name.includes(".") ? name.slice(name.lastIndexOf(".") + 1).toLowerCase() : "";
  if (ext === "mp4") return "video";
  if (ext === "jpg" || ext === "jpeg" || ext === "png") return "photo";
  if (ext === "aac" || ext === "wav" || ext === "m4a") return "audio";
  return "data";
}

function clockMs(value: number | null): number | null {
  if (value == null || value <= 0) return null;
  if (value >= 1e12) return value;
  if (value >= 1e9) return value * 1000;
  return null;
}

function sessionIdMs(id: string): number | null {
  const match = /^(\d{4})(\d{2})(\d{2})-(\d{2})(\d{2})(\d{2})$/.exec(id.trim());
  if (!match) return null;
  const year = Number(match[1]);
  if (year < 2000) return null;
  const ms = new Date(
    year,
    Number(match[2]) - 1,
    Number(match[3]),
    Number(match[4]),
    Number(match[5]),
    Number(match[6]),
  ).getTime();
  return Number.isNaN(ms) ? null : ms;
}

function capturedAtOf(
  session: Record<string, unknown> | null,
  file: Record<string, unknown> | null,
  sessionId: string,
  name: string,
): number {
  const named = /-(\d{10,13})(?:-|\.)/.exec(name);
  return (
    clockMs(numberOf(file?.mtime_ms)) ??
    clockMs(numberOf(file?.mtime)) ??
    clockMs(numberOf(session?.t_start_ms)) ??
    clockMs(numberOf(session?.mtime_ms)) ??
    clockMs(numberOf(session?.t_start)) ??
    clockMs(numberOf(session?.mtime)) ??
    sessionIdMs(sessionId) ??
    clockMs(named ? Number(named[1]) : null) ??
    0
  );
}

function kindOfListedFile(entry: Record<string, unknown> | null, name: string): DeviceFile["kind"] | null {
  // A recording stores thumb.jpg as its poster. It is not a captured still.
  if (isSessionThumb(name)) return null;
  const kind = textOf(entry?.kind)?.toLowerCase() ?? "";
  if (kind === "video") return "video";
  if (kind === "audio") return "audio";
  if (kind === "image" || kind === "photo") return "photo";
  if (kind === "imu") return "data";
  return kindOfRecording(name);
}

function parseRecordings(raw: unknown): DeviceFile[] {
  const row = asRecord(raw);
  const items = Array.isArray(row?.recordings)
    ? row.recordings
    : Array.isArray(raw)
      ? raw
      : [];
  const files: DeviceFile[] = [];
  for (const item of items) {
    const session = asRecord(item);
    const rid = textOf(session?.id);
    if (!rid) continue;
    const listed = Array.isArray(session?.files) ? session.files : [];
    for (const file of listed) {
      const entry = asRecord(file);
      const name = textOf(entry?.name);
      if (!name) continue;
      const kind = kindOfListedFile(entry, name);
      if (!kind) continue;
      const listedKind = textOf(entry?.kind)?.toLowerCase() ?? "";
      const lowerName = name.toLowerCase();
      const sensor =
        listedKind === "imu" || /(^|[^a-z])imu([^a-z]|$)/.test(lowerName)
          ? "imu"
          : listedKind === "tof" || /(^|[^a-z])tof([^a-z]|$)/.test(lowerName)
            ? "tof"
            : null;
      files.push({
        id: `${rid}/${name}`,
        title: name,
        kind,
        sizeBytes: numberOf(entry?.size) ?? 0,
        sessionId: rid,
        streamRole:
          kind === "photo" ? "photo" : kind === "audio" ? "audio" : kind === "data" ? sensor : "leftVideo",
        modalityTags: [],
        children: [],
        capturedAt: capturedAtOf(session, entry, rid, name),
      });
    }
  }
  return files;
}

function recordingDownloadPath(id: string, name: string): string {
  return `/v1/files/download?id=${encodeURIComponent(id)}&name=${encodeURIComponent(name)}`;
}

async function listRecordingsRaw(host: string): Promise<unknown> {
  try {
    let merged: Record<string, unknown> | null = null;
    let offset = 0;
    const limit = 50;
    for (let page = 0; page < 10; page += 1) {
      const raw = await deviceCall(host, "regoggles.files", "files.list", { limit, offset });
      const row = asRecord(raw);
      if (!row) return raw;
      if (!merged) merged = { ...row };
      else {
        const prev = Array.isArray(merged.recordings) ? merged.recordings : [];
        const next = Array.isArray(row.recordings) ? row.recordings : [];
        merged.recordings = prev.concat(next);
        if (row.used_bytes != null) merged.used_bytes = row.used_bytes;
        if (row.count != null) merged.count = row.count;
      }
      merged.more = row.more;
      if (row.more !== true) return merged;
      offset += limit;
    }
    return merged;
  } catch (error) {
    if (
      !(error instanceof DeviceProtocolError) &&
      !(error instanceof DeviceHttpError && (error.detail.includes("404") || error.detail.includes("405")))
    ) {
      throw error;
    }
  }
  return readJson(host, "/v1/files/recordings");
}

async function readFilesStorage(host: string): Promise<unknown> {
  try {
    return await deviceCall(host, "regoggles.files", "files.storage");
  } catch (error) {
    if (
      !(error instanceof DeviceProtocolError) &&
      !(error instanceof DeviceHttpError && (error.detail.includes("404") || error.detail.includes("405")))
    ) {
      throw error;
    }
  }
  return readJson(host, "/v1/files/storage");
}

export async function listFiles(host: string): Promise<DeviceFile[]> {
  filesFromAudio = false;
  filesFromRecordings = false;
  try {
    const listed = parseRecordings(await listRecordingsRaw(host));
    filesFromRecordings = true;
    return listed;
  } catch (error) {
    if (!(error instanceof DeviceProtocolError) &&
      !(error instanceof DeviceHttpError && error.detail.includes("404"))) {
      throw error;
    }
  }
  const response = await boardFetch(host, "/v1/assets");
  if (response.status === 404 || response.status === 405 || response.status === 501) {
    filesFromAudio = true;
    return listAudioFiles(host);
  }
  rejectIfUnwired(response);
  if (!response.ok) throw new DeviceHttpError("rejected", String(response.status));
  const decoded: unknown = await response.json().catch(() => null);
  if (!Array.isArray(decoded)) throw new DeviceHttpError("badBody");
  const kinds = new Set(["video", "photo", "audio", "folder", "data"]);
  return decoded.flatMap((item) => {
    if (!item || typeof item !== "object") return [];
    const row = item as Record<string, unknown>;
    if (typeof row.id !== "string") return [];
    const kind = kinds.has(row.kind as string)
      ? (row.kind as DeviceFile["kind"])
      : "video";
    return [
      {
        id: row.id,
        title: typeof row.title === "string" ? row.title : row.id,
        kind,
        sizeBytes: typeof row.sizeBytes === "number" ? row.sizeBytes : 0,
        sessionId: typeof row.sessionId === "string" ? row.sessionId : null,
        streamRole: typeof row.streamRole === "string" ? row.streamRole : null,
        modalityTags: stringList(row.modalityTags),
        children: fileChildren(row.children),
        capturedAt: numberOf(row.capturedAt) ?? sessionIdMs(typeof row.sessionId === "string" ? row.sessionId : "") ?? 0,
      },
    ];
  });
}

async function listAudioFiles(host: string): Promise<DeviceFile[]> {
  try {
    const decoded = await deviceCall(host, "regoggles.audio", "audio.list");
    const rows = asRecord(decoded)?.music;
    if (Array.isArray(rows)) {
      return rows.flatMap((item) => {
        const row = asRecord(item);
        const name = textOf(row?.name);
        if (!name) return [];
        return [
          {
            id: name,
            title: name,
            kind: "audio",
            sizeBytes: numberOf(row?.size) ?? 0,
            sessionId: null,
            streamRole: "audio",
            modalityTags: ["music"],
            children: [],
            capturedAt: 0,
          },
        ];
      });
    }
  } catch {
    // Fall back to the old files list if this image has no music library.
  }
  const decoded = await readJson(host, "/v1/audio/files");
  const rows = Array.isArray(decoded) ? decoded : asRecord(decoded)?.files;
  if (!Array.isArray(rows)) throw new DeviceHttpError("badBody");
  return rows.flatMap((item) => {
    const row = asRecord(item);
    const name = textOf(row?.name);
    if (!name) return [];
    return [
      {
        id: name,
        title: name,
        kind: "audio",
        sizeBytes: numberOf(row?.size) ?? 0,
        sessionId: null,
        streamRole: "audio",
        modalityTags: [],
        children: [],
        capturedAt: 0,
      },
    ];
  });
}

export async function listMusic(host: string): Promise<DeviceFile[]> {
  return (await listAudioFiles(host)).filter((file) => file.modalityTags.includes("music"));
}

export async function playOnGlasses(
  host: string,
  args: { name?: string; id?: string },
): Promise<void> {
  await deviceCall(host, "regoggles.audio", "audio.play", {
    ...(args.name ? { name: args.name } : {}),
    ...(args.id ? { id: args.id } : {}),
  });
}

export async function pauseGlassesPlayback(host: string): Promise<void> {
  await deviceCall(host, "regoggles.audio", "audio.play.pause");
}

export async function resumeGlassesPlayback(host: string): Promise<void> {
  await deviceCall(host, "regoggles.audio", "audio.play.resume");
}

export async function stopGlassesPlayback(host: string): Promise<void> {
  await deviceCall(host, "regoggles.audio", "audio.play.stop");
}

export async function deleteMusic(host: string, name: string): Promise<void> {
  await deviceCall(host, "regoggles.audio", "audio.delete", { name });
}

export async function uploadMusic(host: string, name: string, body: Blob): Promise<void> {
  const response = await boardFetch(host, `/v1/audio/upload?name=${encodeURIComponent(name)}`, {
    method: "POST",
    headers: { "content-type": "audio/wav" },
    body,
  });
  if (!response.ok) throw new DeviceHttpError("rejected", `http ${response.status}`);
}

export async function readAudioStatus(host: string): Promise<Partial<DeviceFacts>> {
  return speakerFactsFrom(await deviceCall(host, "regoggles.audio", "audio.status")) ?? {};
}

export interface ApiManifest {
  capabilities: string[];
  methods: string[];
  model: string | null;
  fwVersion: string | null;
}

export async function readManifest(host: string): Promise<ApiManifest> {
  const raw = await deviceCall(host, "regoggles.api", "api.manifest");
  const row = asRecord(raw) ?? {};
  const device = asRecord(row.device) ?? {};
  const api = asRecord(row.api) ?? {};
  const objects = asRecord(api.objects) ?? asRecord(row["api.objects"]) ?? {};
  const methods = Object.values(objects).flatMap((value) => {
    const listed = asRecord(value);
    return listed ? Object.keys(listed) : [];
  });
  const capabilities = Array.isArray(row.capabilities)
    ? row.capabilities.map((item) => String(item))
    : [];
  return {
    capabilities,
    methods,
    model: textOf(device.model),
    fwVersion: textOf(device.fw_version),
  };
}

export async function refreshStatusSnapshot(host: string): Promise<Partial<DeviceFacts>> {
  const patch: Partial<DeviceFacts> = {};
  try {
    const live = parseCaptureLive(await deviceCall(host, "regoggles.capture", "capture.status"));
    patch.recording = live.recording;
    patch.recordingAudio = live.recordingAudio;
  } catch {
    // Capture snapshot is best-effort after overflow.
  }
  try {
    Object.assign(patch, await readAudioStatus(host));
  } catch {
    // Speaker snapshot is independent.
  }
  return patch;
}

function audioFilePath(id: string): string {
  return `/v1/audio/file?name=${encodeURIComponent(id)}`;
}

function stringList(value: unknown): string[] {
  if (!Array.isArray(value)) return [];
  return value.filter((item): item is string => typeof item === "string");
}

function fileChildren(value: unknown): DeviceFileChild[] {
  if (!Array.isArray(value)) return [];
  return value.flatMap((item) => {
    if (!item || typeof item !== "object") return [];
    const row = item as Record<string, unknown>;
    if (typeof row.name !== "string" || !row.name) return [];
    return [
      {
        name: row.name,
        format: typeof row.format === "string" ? row.format : null,
        sizeBytes: typeof row.sizeBytes === "number" ? row.sizeBytes : 0,
      },
    ];
  });
}

function filePath(id: string): string {
  const recording = splitRecordingFileId(id);
  if (recording) return recordingDownloadPath(recording[0], recording[1]);
  if (filesFromRecordings || filesFromAudio) return audioFilePath(id);
  return `/v1/assets/${encodeURIComponent(id)}`;
}

export function fileUrl(host: string, id: string): string {
  const url = boardUrl(host, filePath(id));
  const token = authSessions()[host]?.token;
  if (!token) return url;
  return `${url}${url.includes("?") ? "&" : "?"}token=${encodeURIComponent(token)}`;
}

export async function readAssetBlob(host: string, id: string): Promise<Blob> {
  const response = await boardFetch(host, filePath(id));
  rejectIfUnwired(response);
  if (!response.ok) {
    throw new DeviceHttpError("rejected", String(response.status));
  }
  const bytes = await response.arrayBuffer();
  const type = response.headers.get("content-type") || "application/octet-stream";
  return new Blob([bytes], { type: type.includes("json") ? "application/octet-stream" : type });
}

function thumbPaths(id: string): string[] {
  const recording = splitRecordingFileId(id);
  if (!recording) return [`/v1/assets/${encodeURIComponent(id)}/thumb`];
  const name = recording[1];
  if (/\.jpe?g$/i.test(name)) return [recordingDownloadPath(recording[0], name)];
  const paths = [recordingDownloadPath(recording[0], "thumb.jpg")];
  const jpg = name.replace(/\.[^.]+$/, ".jpg");
  if (jpg !== name && jpg !== "thumb.jpg") paths.push(recordingDownloadPath(recording[0], jpg));
  return paths;
}

export function thumbPath(id: string): string {
  return thumbPaths(id)[0];
}

export async function readThumb(host: string, id: string): Promise<Uint8Array | null> {
  for (const path of thumbPaths(id)) {
    try {
      const response = await boardFetch(host, path);
      if (!response.ok) continue;
      const bytes = new Uint8Array(await response.arrayBuffer());
      if (looksLikeJpeg(bytes)) return bytes;
    } catch {
      continue;
    }
  }
  return null;
}

export async function readAssetRange(
  host: string,
  id: string,
  offset: number,
  signal: AbortSignal,
): Promise<Response> {
  const headers: Record<string, string> = {};
  if (offset > 0) headers.range = `bytes=${offset}-`;
  return boardFetch(host, filePath(id), { headers, signal });
}

function scanRows(raw: unknown): unknown[] {
  if (Array.isArray(raw)) return raw;
  const row = asRecord(raw);
  if (!row) return [];
  for (const key of ["results", "networks", "aList", ""]) {
    const value = row[key];
    if (Array.isArray(value)) return value;
  }
  const nested = Object.values(row).find((value) => Array.isArray(value));
  return Array.isArray(nested) ? nested : [];
}

function isSecure(value: unknown): boolean {
  if (value === true || value === 1) return true;
  if (value === false || value === 0 || value == null) return false;
  const text = String(value).toLowerCase();
  return text !== "" && text !== "open" && text !== "false" && text !== "none";
}

export function uploadFirmware(
  host: string,
  body: Blob,
  onProgress?: (ratio: number) => void,
): Promise<string> {
  return new Promise((resolve, reject) => {
    const xhr = new XMLHttpRequest();
    xhr.open("POST", boardUrl(host, "/v1/ota/upload"));
    xhr.setRequestHeader("content-type", "application/octet-stream");
    const token = authHeader(host);
    if (token) xhr.setRequestHeader("authorization", token);
    if (pageIsLocal()) xhr.setRequestHeader("x-board-host", host);
    xhr.upload.onprogress = (event) => {
      if (!event.lengthComputable || !onProgress) return;
      onProgress(event.loaded / event.total);
    };
    xhr.onerror = () => reject(new DeviceHttpError("unreachable", host));
    xhr.onload = () => {
      let decoded: unknown = null;
      try {
        decoded = JSON.parse(xhr.responseText);
      } catch {
        decoded = null;
      }
      if (xhr.status === 401 || xhr.status === 403) {
        reject(new DeviceHttpError("unauthorized", envelopeError(decoded) ?? "unauthorized"));
        return;
      }
      if (xhr.status === 404 || xhr.status === 405 || xhr.status === 501) {
        reject(new DeviceProtocolError());
        return;
      }
      if (xhr.status < 200 || xhr.status >= 300) {
        reject(new DeviceHttpError("rejected", envelopeError(decoded) ?? String(xhr.status)));
        return;
      }
      const path = textOf(asRecord(decoded)?.path);
      if (!path) {
        reject(new DeviceHttpError("badBody"));
        return;
      }
      resolve(path);
    };
    xhr.send(body);
  });
}

const WQ_MAGIC = [0x43, 0x65, 0xcd, 0xab];

/**
 * Whether a package carries the companion chip's FOTA magic.
 *
 * This is a *hint* only — a SAMD21 slot image has no magic and is still a
 * `.bin`, so the target the user picked is what decides where a package goes.
 */
export async function isWqFirmwareFile(file: Blob): Promise<boolean> {
  const header = new Uint8Array(await file.slice(0, 4).arrayBuffer());
  return (
    header.length >= 4 &&
    header[0] === WQ_MAGIC[0] &&
    header[1] === WQ_MAGIC[1] &&
    header[2] === WQ_MAGIC[2] &&
    header[3] === WQ_MAGIC[3]
  );
}

/**
 * Install targets. Firmware v0.0.4 (`d52ec39`) added a third one, the SAMD21
 * expansion module. None of them can be inferred from the file: `/v1/ota/upload`
 * renames every upload to `regoggles-upload-*.swu` and a module slot image is a
 * plain `.bin`, exactly like a companion FOTA. The user's pick is the only
 * reliable source, so this is an explicit type rather than a string test.
 */
export type OtaTarget = "board" | "wq" | "samd21" | "py32";

const INSTALL_METHOD: Record<OtaTarget, string> = {
  board: "ota.install.local",
  wq: "ota.wq.install",
  samd21: "ota.samd21.install",
  py32: "ota.py32.install",
};

const STATUS_METHOD: Record<OtaTarget, string> = {
  board: "ota.status",
  wq: "ota.wq.status",
  samd21: "ota.samd21.status",
  py32: "ota.py32.status",
};

export function otaTargetOf(value: unknown): OtaTarget {
  const raw = `${value ?? ""}`.toLowerCase();
  if (raw === "wq") return "wq";
  if (raw === "samd21") return "samd21";
  if (raw === "py32") return "py32";
  return "board";
}

export interface Py32Status {
  present: boolean;
  bootloader: boolean;
  version: string | null;
  bundledVersion: string | null;
  bundledPath: string | null;
  updateAvailable: boolean;
}

/** The bundled version, with its build when the version alone matches what runs. */
function py32BundledLabel(
  running: string | null,
  bundled: Record<string, unknown> | null,
): string | null {
  const version = textOf(bundled?.version);
  const build = textOf(bundled?.build);
  if (version && version !== running) return version;
  return [version, build].filter(Boolean).join(" ") || null;
}

/** Camera-bridge status. Null when this image has no `ota.py32.status`. */
export async function readPy32Status(host: string): Promise<Py32Status | null> {
  try {
    const row = asRecord(await deviceCall(host, "regoggles.ota", "ota.py32.status"));
    if (!row) return null;
    const present = row.present !== false && row.present !== 0;
    const bundled = asRecord(row.bundled);
    const version = textOf(row.version) ?? textOf(row.build);
    return {
      present,
      bootloader: row.bootloader !== false && row.bootloader !== 0,
      version,
      bundledVersion: py32BundledLabel(version, bundled),
      bundledPath: textOf(bundled?.path),
      updateAvailable:
        (row.update_available === true || row.update_available === 1) &&
        Boolean(textOf(bundled?.path)),
    };
  } catch {
    return null;
  }
}

export interface PlaybackVolume {
  musicDb: number;
  voiceDb: number;
  toneDb: number;
}

function volumeOf(raw: unknown): PlaybackVolume | null {
  const row = asRecord(raw);
  const musicDb = numberOf(row?.music_db);
  const voiceDb = numberOf(row?.voice_db);
  const toneDb = numberOf(row?.tone_db);
  if (musicDb == null || voiceDb == null || toneDb == null) return null;
  return { musicDb, voiceDb, toneDb };
}

export async function readPlaybackVolume(host: string): Promise<PlaybackVolume | null> {
  try {
    return volumeOf(await deviceCall(host, "regoggles.audio", "audio.volume.get"));
  } catch {
    return null;
  }
}

export async function setPlaybackVolume(
  host: string,
  levels: Partial<PlaybackVolume>,
): Promise<PlaybackVolume> {
  const row = await deviceCall(host, "regoggles.audio", "audio.volume.set", {
    ...(levels.musicDb != null ? { music_db: levels.musicDb } : {}),
    ...(levels.voiceDb != null ? { voice_db: levels.voiceDb } : {}),
    ...(levels.toneDb != null ? { tone_db: levels.toneDb } : {}),
  });
  const volume = volumeOf(row);
  if (!volume) throw new DeviceHttpError("badBody");
  return volume;
}

export async function installFirmware(
  host: string,
  path: string,
  target: OtaTarget = "board",
): Promise<unknown> {
  return deviceCall(host, "regoggles.ota", INSTALL_METHOD[target], { path });
}

export async function readWqStatus(host: string): Promise<Record<string, unknown>> {
  return asRecord(await deviceCall(host, "regoggles.ota", "ota.wq.status")) ?? {};
}

export interface WqBundled {
  version: string;
  path: string;
  updateAvailable: boolean;
}

/** otad sets `update_available` when the checked bundled image differs from the running one. */
export function wqBundledOf(row: Record<string, unknown> | null): WqBundled | null {
  const bundled = asRecord(row?.bundled);
  const version = textOf(bundled?.version);
  const path = textOf(bundled?.path);
  if (!version || !path) return null;
  return {
    version,
    path,
    updateAvailable: row?.update_available === true || row?.update_available === 1,
  };
}

export async function readOtaStatus(host: string): Promise<Record<string, unknown>> {
  return asRecord(await deviceCall(host, "regoggles.ota", "ota.status")) ?? {};
}

/** Module status: `{present, fw, link, version, build_id, active_slot, install{…}}`. */
export async function readModuleStatus(host: string): Promise<Record<string, unknown>> {
  return asRecord(await deviceCall(host, "regoggles.ota", "ota.samd21.status")) ?? {};
}

/**
 * Module build id, or null when slot 2 holds no IO expansion module. Served by
 * the module's own driver through the bridge, so this also fails on images too
 * old to know the target — both cases mean "nothing to update here".
 */
export async function readModuleVersion(host: string): Promise<string | null> {
  try {
    const status = await readModuleStatus(host);
    if (status.present === false || status.present === 0) return null;
    return (
      textOf(status.build_id) ?? textOf(status.fw) ?? textOf(status.version) ?? null
    );
  } catch {
    return null;
  }
}

/**
 * Outcome of the SAMD21 post-ACTIVATE self-test (`529b22b`).
 *
 * A CRC-valid but broken app still boots and confirms, so otad now hands the
 * module over with `0xB0` and waits. Failure is not one thing:
 * - `rolledBack`: the bootloader flipped back to the previous slot — retrying
 *   is safe.
 * - `needsSwd`: the trial never expired; another install will not recover it.
 */
export type Samd21SelftestFailure =
  | { kind: "rolledBack"; slot: string }
  | { kind: "needsSwd"; slot: string }
  | { kind: "failed" };

const ROLLED_BACK_SLOT = /rolled back to slot\s*([ABab])/i;
const STILL_ON_SLOT = /still on slot\s*([ABab])/i;

/** Reads `ota.samd21.status.install.error`. Null for any other install failure. */
export function samd21SelftestFailureOf(raw: unknown): Samd21SelftestFailure | null {
  const text = `${raw ?? ""}`.trim();
  if (!text) return null;
  const rolled = ROLLED_BACK_SLOT.exec(text);
  if (rolled) return { kind: "rolledBack", slot: rolled[1].toUpperCase() };
  const stuck = STILL_ON_SLOT.exec(text);
  if (stuck && /swd/i.test(text)) {
    return { kind: "needsSwd", slot: stuck[1].toUpperCase() };
  }
  if (/selftest/i.test(text)) return { kind: "failed" };
  return null;
}

/** Install state for any target, normalised to `{state, installId, pct, error}`. */
export async function readInstallState(
  host: string,
  target: OtaTarget,
): Promise<{ state: string; installId: number | null; pct: number; error: string | null }> {
  const status = asRecord(await deviceCall(host, "regoggles.ota", STATUS_METHOD[target]));
  // The module keeps its own fields at the top level and the install progress in
  // an `install` sub-object; the companion nests it the same way.
  const nested = asRecord(status?.install);
  const row = target === "board" ? status : { ...status, ...nested };
  return {
    state: textOf(row?.state) ?? "",
    installId: numberOf(row?.install_id),
    pct: numberOf(row?.pct) ?? 0,
    error: textOf(row?.error) ?? textOf(row?.last_error),
  };
}

export async function checkUpgrade(host: string): Promise<string> {
  const status = asRecord(await deviceCall(host, "regoggles.ota", "ota.status"));
  const current =
    textOf(status?.current) ??
    textOf(status?.version) ??
    textOf(status?.fw_version) ??
    textOf(status?.slot);
  if (current) return current;
  const info = factsFrom(await deviceCall(host, "regoggles.system", "sys.info"));
  if (info?.firmware) return info.firmware;
  throw new DeviceHttpError("badBody");
}

export interface OtaLocalImage {
  path: string;
  sizeBytes: number;
  sha256: string | null;
  /** Which install target the device says this row belongs to. */
  target: OtaTarget;
  /** Companion build tag from the image name, when the device reports one. */
  version?: string | null;
}

export async function listOtaImages(host: string): Promise<OtaLocalImage[]> {
  const row = asRecord(await deviceCall(host, "regoggles.ota", "ota.list.local"));
  const list = Array.isArray(row?.images) ? row.images : [];
  return list.flatMap((item) => {
    const image = asRecord(item);
    const path = textOf(image?.file);
    if (!path) return [];
    const name = path.replaceAll("\\", "/").split("/").pop() ?? path;
    if (name.startsWith("regoggles-upload-")) return [];
    return [
      {
        path,
        sizeBytes: numberOf(image?.size) ?? 0,
        sha256: textOf(image?.sha256),
        target: otaTargetOf(image?.target),
        version: textOf(image?.version),
      },
    ];
  });
}

export async function cancelOta(host: string, installId: number): Promise<unknown> {
  return deviceCall(host, "regoggles.ota", "ota.cancel", { install_id: installId });
}

export async function rollbackOta(host: string): Promise<unknown> {
  return deviceCall(host, "regoggles.ota", "ota.rollback");
}

export function recordingsLibrary(): boolean {
  return filesFromRecordings;
}

export function filesExportPath(ids: string[]): string {
  const listed = ids.map((id) => id.trim()).filter(Boolean).slice(0, 20);
  return `/v1/files/export?ids=${listed.map(encodeURIComponent).join(",")}`;
}

export function sessionExportUrl(host: string, ids: string | string[]): string {
  const listed = (Array.isArray(ids) ? ids : [ids]).map((id) => id.trim()).filter(Boolean);
  const path = filesExportPath(listed);
  const url = boardUrl(host, path);
  const token = authSessions()[host]?.token;
  if (!token) return url;
  return `${url}${url.includes("?") ? "&" : "?"}token=${encodeURIComponent(token)}`;
}

export async function readSessionExport(
  host: string,
  ids: string | string[],
  signal: AbortSignal,
): Promise<Response> {
  const listed = (Array.isArray(ids) ? ids : [ids]).map((id) => id.trim()).filter(Boolean);
  return boardFetch(host, filesExportPath(listed), { signal });
}

export async function forgetDevice(
  host: string,
  _factory: boolean,
): Promise<"sent" | "local"> {
  try {
    await deviceCall(host, "regoggles.bt", "bt.devices.forget", { confirm: true });
    await logoutDevice(host).catch(() => undefined);
    return "sent";
  } catch (error) {
    if (error instanceof DeviceHttpError && error.code === "unreachable") {
      await logoutDevice(host).catch(() => undefined);
      return "local";
    }
    throw error;
  }
}

export interface DeviceLogFile {
  name: string;
  bytes: number;
  mtime: number;
}

export async function listLogs(host: string): Promise<DeviceLogFile[]> {
  const raw = await deviceCall(host, "regoggles.log", "log.list");
  const row = asRecord(raw);
  const listed = Array.isArray(row?.logs) ? row.logs : Array.isArray(raw) ? raw : [];
  return listed.flatMap((item) => {
    const log = asRecord(item);
    const name = textOf(log?.name);
    if (!name) return [];
    return [{ name, bytes: numberOf(log?.bytes) ?? 0, mtime: numberOf(log?.mtime) ?? 0 }];
  });
}

export async function tailLog(host: string, name: string, lines = 200): Promise<string[]> {
  const raw = await deviceCall(host, "regoggles.log", "log.tail", { name, lines });
  const row = asRecord(raw);
  return Array.isArray(row?.lines) ? row.lines.map((line) => String(line)) : [];
}

export async function downloadLogBundle(host: string): Promise<Blob> {
  const response = await boardFetch(host, "/v1/log/bundle");
  if (!response.ok) throw new DeviceHttpError("rejected", `http ${response.status}`);
  return response.blob();
}

export async function downloadSystemReport(host: string): Promise<Blob> {
  const response = await boardFetch(host, "/v1/system/report");
  if (!response.ok) throw new DeviceHttpError("rejected", `http ${response.status}`);
  return response.blob();
}

export function parseImuSamplesEvent(payload: unknown): ImuSample | null {
  const body = asRecord(payload);
  const listed = body?.s;
  if (Array.isArray(listed) && listed.length > 0) {
    const last = listed[listed.length - 1];
    if (Array.isArray(last) && last.length >= 7) {
      return {
        ax: numberOf(last[1]),
        ay: numberOf(last[2]),
        az: numberOf(last[3]),
        gx: numberOf(last[4]),
        gy: numberOf(last[5]),
        gz: numberOf(last[6]),
        temp: null,
      };
    }
  }
  return parseImuSample(payload);
}

export async function setImuLive(host: string, on: boolean, id = "imu0"): Promise<boolean> {
  const raw = await deviceCall(
    host,
    "regoggles.sensor",
    on ? "sensor.live.start" : "sensor.live.stop",
    { id },
  );
  const row = asRecord(raw);
  if (row?.error && row.on !== true) throw new DeviceHttpError("rejected", String(row.error));
  if (typeof row?.on === "boolean") return row.on;
  const live = row?.live;
  if (Array.isArray(live)) return on ? live.length > 0 : live.length === 0;
  return on;
}

export async function setPassword(
  host: string,
  oldPassword: string,
  nextPassword: string,
  user = "root",
): Promise<void> {
  await deviceCall(host, "regoggles.auth", "auth.password.set", {
    user,
    old: oldPassword,
    new: nextPassword,
  });
}

export async function readHealth(host: string): Promise<string | null> {
  const row = asRecord(await deviceCall(host, "regoggles.system", "sys.health"));
  return textOf(row?.level);
}

export function sendTerminal(_line: string): Promise<void> {
  return pending();
}

export function terminalUrl(host: string, token: string): string {
  const query = `token=${encodeURIComponent(token)}`;
  if (!pageIsLocal()) {
    const proto = location.protocol === "https:" ? "wss:" : "ws:";
    return `${proto}//${host}/v1/term?${query}`;
  }
  const proto = location.protocol === "https:" ? "wss:" : "ws:";
  return `${proto}//${location.host}/v1/term?board=${encodeURIComponent(host)}&${query}`;
}

export function setForward(_enabled: boolean): Promise<void> {
  return pending();
}

export interface BtPairingStatus {
  open: boolean;
  auto: boolean;
  paired: boolean;
  windowS: number;
  remainingS: number;
  peerName: string | null;
}

function parseBtStatus(raw: unknown): BtPairingStatus | null {
  const row = asRecord(raw);
  if (!row || !("open" in row || "window_s" in row || "paired" in row)) return null;
  return {
    open: row.open === true || row.open === 1,
    auto: row.auto === true || row.auto === 1,
    paired: row.paired === true || row.paired === 1,
    windowS: numberOf(row.window_s) ?? 120,
    remainingS: numberOf(row.remaining_s) ?? 0,
    peerName: textOf(row.peer_name) ?? textOf(row.peer),
  };
}

export async function readBt(host: string): Promise<BtPairingStatus | null> {
  return parseBtStatus(await deviceCall(host, "regoggles.bt", "bt.status"));
}

export async function openBtWindow(host: string, windowS = 120): Promise<BtPairingStatus | null> {
  return parseBtStatus(await deviceCall(host, "regoggles.bt", "bt.pairing.open", { window_s: windowS }));
}

export async function closeBtWindow(host: string): Promise<BtPairingStatus | null> {
  return openBtWindow(host, 0);
}

export interface TofLive {
  present: boolean;
  streaming: boolean;
  hflip: boolean;
  vflip: boolean;
  fps: number | null;
  frames: number | null;
  hz: number | null;
  sampleHz: number | null;
  framePeriodUs: number | null;
  minMm: number | null;
  minX: number | null;
  minY: number | null;
  validPct: number | null;
  meanMm: number | null;
  zoneW: number;
  zoneH: number;
}

export interface TofDepth {
  width: number;
  height: number;
  seq: number;
  mm: Uint16Array;
}

function flagOf(value: unknown): boolean {
  return value === true || value === 1 || value === "1";
}

export function parseTofStatus(raw: unknown): TofLive | null {
  const row = asRecord(raw);
  if (!row) return null;
  const zones = asRecord(row.zones);
  const last = asRecord(row.last);
  return {
    present: flagOf(row.present),
    streaming: row.state === "streaming",
    hflip: flagOf(row.hflip),
    vflip: flagOf(row.vflip),
    fps: numberOf(row.fps),
    frames: numberOf(row.frames),
    hz: numberOf(row.hz),
    sampleHz: numberOf(row.sample_hz),
    framePeriodUs: numberOf(row.frame_period_us),
    minMm: numberOf(last?.min_mm),
    minX: numberOf(last?.min_x),
    minY: numberOf(last?.min_y),
    validPct: numberOf(last?.valid_pct),
    meanMm: numberOf(last?.mean_mm),
    zoneW: numberOf(zones?.w) ?? 54,
    zoneH: numberOf(zones?.h) ?? 42,
  };
}

export function parseTofDepth(bytes: Uint8Array): TofDepth | null {
  if (bytes.byteLength < 32) return null;
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  if (view.getUint32(0, true) !== 0x46544752) return null;
  const width = view.getUint16(8, true);
  const height = view.getUint16(10, true);
  const mask = view.getUint16(12, true);
  if (width <= 0 || height <= 0 || (mask & 1) === 0) return null;
  const count = width * height;
  if (bytes.byteLength < 32 + count * 2) return null;
  const mm = new Uint16Array(count);
  for (let index = 0; index < count; index += 1) {
    mm[index] = view.getUint16(32 + index * 2, true) & 0x7fff;
  }
  return { width, height, seq: view.getUint32(16, true), mm };
}

export async function readTofStatus(host: string): Promise<TofLive | null> {
  try {
    return parseTofStatus(await deviceCall(host, "regoggles.tof", "tof.status"));
  } catch (error) {
    if (error instanceof DeviceProtocolError) return null;
    throw error;
  }
}

export async function startTof(host: string, hz = 30): Promise<TofLive | null> {
  await deviceCall(host, "regoggles.tof", "tof.start", { hz, sample_hz: 5 });
  return readTofStatus(host);
}

export async function stopTof(host: string): Promise<TofLive | null> {
  await deviceCall(host, "regoggles.tof", "tof.stop");
  return readTofStatus(host);
}

export async function setTofFlip(host: string, hflip: boolean, vflip: boolean): Promise<void> {
  await deviceCall(host, "regoggles.tof", "tof.flip.set", { hflip, vflip });
}

export async function readTofFrame(host: string): Promise<TofDepth | null> {
  const response = await boardFetch(host, "/v1/tof/frame.bin");
  if (response.status === 404) return null;
  if (!response.ok) throw new DeviceHttpError("rejected", String(response.status));
  return parseTofDepth(new Uint8Array(await response.arrayBuffer()));
}
