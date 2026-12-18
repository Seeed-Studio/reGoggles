const CAMERA_KEY = "regoggles.cameraParams";

export interface CameraChoice {
  photoRes: string;
  videoCodec: string;
  /** Camera 1. Photo uses the same size. */
  videoRes: string;
  /** Camera 2. Older saves have no field, so it starts as [videoRes]. */
  videoRes1: string;
  /** Camera 1 encoder bitrate in bps. Default is low. */
  videoBitrate: number;
  /** Camera 2. Older saves copy [videoBitrate]. */
  videoBitrate1: number;
  frameRate: string;
  segmentS: number;
  durationS: number;
  audioMode: "mp4" | "wav";
  imuOdr: number;
  /** 0 left, 1 right, 2 middle. Default is all three. */
  mics: number[];
  /** Record gain, −30..30. 0 is the firmware default and is not sent. */
  gainDb: number;
  saved: boolean;
}

export const DEFAULT_CAMERA: CameraChoice = {
  photoRes: "2000 × 1488",
  videoCodec: "H.264",
  videoRes: "1280 × 720",
  videoRes1: "1280 × 720",
  videoBitrate: 2_000_000,
  videoBitrate1: 2_000_000,
  frameRate: "30 fps",
  segmentS: 60,
  durationS: 0,
  audioMode: "mp4",
  imuOdr: 120,
  mics: [0, 1, 2],
  gainDb: 0,
  saved: false,
};

const DEFAULT_MICS = [0, 1, 2];

function sameMics(mics: number[]): boolean {
  return mics.length === 3 && DEFAULT_MICS.every((id) => mics.includes(id));
}

export const VIDEO_RESOLUTIONS = [
  { label: "2000 × 1488", w: 2000, h: 1488 },
  { label: "1920 × 1080", w: 1920, h: 1080 },
  { label: "1280 × 720", w: 1280, h: 720 },
] as const;

/** Low 2 Mbps (default), high 4 Mbps. Dual start sends one shared main. */
export const VIDEO_BITRATES = [2_000_000, 4_000_000] as const;

export function normalizeBitrate(value: unknown): number {
  const bps = typeof value === "number" ? value : Number(value);
  return bps === 4_000_000 ? 4_000_000 : 2_000_000;
}

export function bitrateQuality(bps: number): "high" | "low" {
  return bps >= 3_000_000 ? "high" : "low";
}

export function normalizeVideoRes(value: string): string {
  if (value.includes("2000")) return VIDEO_RESOLUTIONS[0].label;
  if (value.includes("1920") || value === "1080p") return VIDEO_RESOLUTIONS[1].label;
  if (value.includes("1280") || value.includes("720")) return VIDEO_RESOLUTIONS[2].label;
  return DEFAULT_CAMERA.videoRes;
}

export const SEGMENT_OPTIONS = [0, 15, 30, 60, 120] as const;
export const DURATION_OPTIONS = [0, 10, 30, 60, 300] as const;
export const IMU_ODR_OPTIONS = [60, 120, 240, 480, 960] as const;

export function resolutionFor(choice: CameraChoice, cam: number): string {
  return cam === 1 ? choice.videoRes1 : choice.videoRes;
}

export function bitrateFor(choice: CameraChoice, cam: number): number {
  return normalizeBitrate(cam === 1 ? choice.videoBitrate1 : choice.videoBitrate);
}

export function resolutionFromSize(w: number, h: number): string {
  if (w >= 1920 && w < 2000) return VIDEO_RESOLUTIONS[1].label;
  if (w <= 1280 || h <= 720) return VIDEO_RESOLUTIONS[2].label;
  return VIDEO_RESOLUTIONS[0].label;
}

/** Which camera's saved `main` currently owns the running encoder.
 * Dual process shares one main: Camera 2 tab owns it, otherwise Camera 1.
 * The other camera keeps its locally saved values. */
export function firmwareOwnerCam(
  live: { running: boolean; activeCams: number[] },
  pageCam: number,
): number | null {
  if (!live.running || live.activeCams.length === 0) return null;
  const dual = live.activeCams.includes(0) && live.activeCams.includes(1);
  if (dual) return pageCam === 1 ? 1 : 0;
  if (live.activeCams.includes(pageCam)) return pageCam;
  return live.activeCams[0] ?? null;
}

/** Fill one camera from `camera.status` `main`. Idle cams keep the local choice. */
export function applyLiveMain(
  choice: CameraChoice,
  cam: number,
  live: {
    running: boolean;
    activeCams: number[];
    width: number | null;
    height: number | null;
    bitrate: number | null;
  },
): CameraChoice {
  if (!live.running || !live.activeCams.includes(cam) || live.width == null || live.height == null) {
    return choice;
  }
  const label = resolutionFromSize(live.width, live.height);
  const bitrate = normalizeBitrate(live.bitrate ?? DEFAULT_CAMERA.videoBitrate);
  return cam === 1
    ? { ...choice, videoRes1: label, videoBitrate1: bitrate }
    : { ...choice, videoRes: label, photoRes: label, videoBitrate: bitrate };
}

function sameStream(
  shared: { w: number; h: number; bitrate: number },
  main: { w: number; h: number; bitrate: number } | undefined,
): boolean {
  return (
    !!main &&
    !mainMismatch(
      { width: shared.w, height: shared.h, bitrate: shared.bitrate },
      main,
    )
  );
}

/** Which cards follow a dual stream's one shared `main`. */
function dualTargets(
  choice: CameraChoice,
  shared: { w: number; h: number; bitrate: number },
  dualStart?: { view: 0 | 1; main: { w: number; h: number; bitrate: number } } | null,
): Array<0 | 1> {
  if (dualStart && sameStream(shared, dualStart.main)) return [dualStart.view];
  const local = (cam: 0 | 1) => streamMain({ ...choice, saved: true }, cam);
  const match0 = sameStream(shared, local(0));
  const match1 = sameStream(shared, local(1));
  if (match0 && !match1) return [0];
  if (match1 && !match0) return [1];
  if (match0 && match1) return [];
  // Another client applied a main neither card has. Both legs are running
  // it, so both cards follow.
  return [0, 1];
}

/** Firmware is source of truth for the camera whose `main` is running.
 * Dual shares one `main`. This page keeps the other card when it started
 * that main, or when the main is the other card's saved choice. */
export function applyLiveMains(
  choice: CameraChoice,
  live: {
    running: boolean;
    activeCams: number[];
    viewCam: number;
    mains?: Partial<Record<0 | 1, { w: number; h: number; bitrate: number }>>;
  },
  dualStart?: { view: 0 | 1; main: { w: number; h: number; bitrate: number } } | null,
): CameraChoice {
  if (!live.running) return choice;
  const dual = live.activeCams.includes(0) && live.activeCams.includes(1);
  const main0 = live.mains?.[0];
  const main1 = live.mains?.[1];
  const mixed =
    dual &&
    !!main0 &&
    !!main1 &&
    (main0.w !== main1.w || main0.h !== main1.h || main0.bitrate !== main1.bitrate);
  const shared = main0 ?? main1;
  const owned: Array<0 | 1> =
    dual && shared && !mixed ? dualTargets(choice, shared, dualStart) : [0, 1];
  let next = choice;
  for (const cam of [0, 1] as const) {
    if (!live.activeCams.includes(cam) || !owned.includes(cam)) continue;
    const main = live.mains?.[cam] ?? (dual ? shared : undefined);
    if (!main) continue;
    next = applyLiveMain(next, cam, {
      running: true,
      activeCams: [cam],
      width: main.w,
      height: main.h,
      bitrate: main.bitrate,
    });
  }
  return next;
}

/** Same `camera.stream.start` / `capture.start` `main` as the App:
 * `{w,h,fps:30,bitrate}` with 2 Mbps low and 4 Mbps high. Quality names stay in the UI. */
export function streamMain(
  choice: CameraChoice,
  cam = 0,
): { w: number; h: number; fps: number; bitrate: number } | undefined {
  if (!choice.saved) return undefined;
  const label = normalizeVideoRes(resolutionFor(choice, cam));
  const size = VIDEO_RESOLUTIONS.find((item) => item.label === label) ?? VIDEO_RESOLUTIONS[0];
  return { w: size.w, h: size.h, fps: 30, bitrate: bitrateFor(choice, cam) };
}

/** Dual preview: one main for both cameras. Firmware dual cannot mix
 * sizes or bitrates; an idle cam0 would otherwise fall back to 1280x720@15. */
export function dualPreviewMain(
  choice: CameraChoice,
): { w: number; h: number; fps: number; bitrate: number } {
  const saved = streamMain({ ...choice, saved: true }, 0);
  return {
    w: saved?.w ?? 1280,
    h: saved?.h ?? 720,
    fps: 30,
    bitrate: saved?.bitrate ?? DEFAULT_CAMERA.videoBitrate,
  };
}

export type PreviewTab = "camera1" | "camera2" | "dual";

export function applyPreviewTab(
  live: { running: boolean; activeCams: number[]; viewCam: number },
  page: { cam: number; dual: boolean },
): PreviewTab {
  const owner = firmwareOwnerCam(live, live.running ? live.viewCam : page.cam);
  if (owner === 1) return "camera2";
  if (page.dual) return "dual";
  return "camera1";
}

/** Camera 2's firmware process is dual-mode and both legs share one `main`:
 * the Camera 2 tab sends Camera 2's, the dual tab sends Camera 1's. */
export function previewOffer(
  choice: CameraChoice,
  tab: PreviewTab,
): {
  cams: number[];
  main: { w: number; h: number; fps: number; bitrate: number };
  mains: Partial<Record<0 | 1, { w: number; h: number; fps: number; bitrate: number }>>;
  viewCam: number;
} {
  const saved = { ...choice, saved: true };
  const main0 = streamMain(saved, 0) ?? dualPreviewMain(saved);
  const main1 = streamMain(saved, 1) ?? dualPreviewMain(saved);
  if (tab === "dual") {
    return { cams: [0, 1], main: main0, mains: { 0: main0, 1: main1 }, viewCam: 0 };
  }
  if (tab === "camera2") {
    return { cams: [0, 1], main: main1, mains: { 0: main0, 1: main1 }, viewCam: 1 };
  }
  return { cams: [0], main: main0, mains: { 0: main0 }, viewCam: 0 };
}

export function mainMismatch(
  live: { width: number | null; height: number | null; bitrate: number | null },
  main: { w: number; h: number; bitrate: number },
): boolean {
  if (live.width != null && live.width !== main.w) return true;
  if (live.height != null && live.height !== main.h) return true;
  if (live.bitrate != null && live.bitrate !== main.bitrate) return true;
  return false;
}

export function mainsMismatch(
  live: {
    activeCams: number[];
    mains?: Partial<Record<0 | 1, { w: number; h: number; bitrate: number }>>;
    width: number | null;
    height: number | null;
    bitrate: number | null;
    viewCam?: number;
  },
  mains: Partial<Record<0 | 1, { w: number; h: number; bitrate: number }>>,
): boolean {
  const view = live.viewCam === 1 ? 1 : 0;
  const offered = mains[view] ?? mains[0];
  if (!offered) return false;
  const dual = live.activeCams.includes(0) && live.activeCams.includes(1);
  if (live.mains && dual) {
    return [0, 1].some((cam) => {
      const actual = live.mains?.[cam as 0 | 1];
      return actual != null && mainMismatch(
        { width: actual.w, height: actual.h, bitrate: actual.bitrate },
        offered,
      );
    });
  }
  return mainMismatch(live, offered);
}

export function captureStartArgs(
  choice: CameraChoice,
  types: string[],
  video?: { w: number; h: number; fps: number; bitrate: number },
): Record<string, unknown> {
  const hasVideo = types.includes("video0") || types.includes("video1");
  return {
    types,
    segment_s: choice.segmentS,
    ...(choice.durationS > 0 ? { duration_s: choice.durationS } : {}),
    ...(types.some((type) => type.startsWith("imu")) ? { imu_odr: choice.imuOdr } : {}),
    ...(types.includes("audio") ? { audio_mode: hasVideo ? choice.audioMode : "wav" } : {}),
    ...(types.includes("audio") && !sameMics(choice.mics) ? { audio_mics: choice.mics } : {}),
    ...(types.includes("audio") && choice.gainDb !== 0 ? { audio_gain_db: choice.gainDb } : {}),
    ...(video ? { video } : {}),
  };
}

function micsOf(raw: unknown): number[] {
  if (!Array.isArray(raw)) return DEFAULT_CAMERA.mics;
  const picked: number[] = [];
  for (const item of raw) {
    const value = typeof item === "number" ? item : Number(item);
    if (!Number.isInteger(value) || value < 0 || value > 2 || picked.includes(value)) continue;
    picked.push(value);
  }
  return picked.length > 0 ? picked : DEFAULT_CAMERA.mics;
}

function gainOf(raw: unknown): number {
  const value = typeof raw === "number" ? raw : Number(raw);
  if (!Number.isFinite(value)) return 0;
  return Math.max(-30, Math.min(30, Math.round(value)));
}

function pickInt(raw: unknown, allowed: readonly number[], fallback: number): number {
  const value = typeof raw === "number" ? raw : Number(raw);
  return Number.isFinite(value) && allowed.includes(value) ? value : fallback;
}

function asChoice(row: unknown): CameraChoice {
  if (!row || typeof row !== "object") return DEFAULT_CAMERA;
  const body = row as Record<string, unknown>;
  return {
    photoRes: DEFAULT_CAMERA.photoRes,
    videoCodec: "H.264",
    videoRes: normalizeVideoRes(typeof body.videoRes === "string" ? body.videoRes : DEFAULT_CAMERA.videoRes),
    videoRes1: normalizeVideoRes(
      typeof body.videoRes1 === "string"
        ? body.videoRes1
        : typeof body.videoRes === "string"
          ? body.videoRes
          : DEFAULT_CAMERA.videoRes1,
    ),
    videoBitrate: normalizeBitrate(body.videoBitrate),
    videoBitrate1: normalizeBitrate(
      body.videoBitrate1 === undefined ? body.videoBitrate : body.videoBitrate1,
    ),
    frameRate: "30 fps",
    segmentS: pickInt(body.segmentS, SEGMENT_OPTIONS, DEFAULT_CAMERA.segmentS),
    durationS: pickInt(body.durationS, DURATION_OPTIONS, DEFAULT_CAMERA.durationS),
    audioMode: body.audioMode === "wav" ? "wav" : "mp4",
    imuOdr: pickInt(body.imuOdr, IMU_ODR_OPTIONS, DEFAULT_CAMERA.imuOdr),
    mics: micsOf(body.mics),
    gainDb: gainOf(body.gainDb),
    saved: body.saved === true,
  };
}

export function readCameraParams(host: string): CameraChoice {
  try {
    const raw = localStorage.getItem(CAMERA_KEY);
    if (!raw) return DEFAULT_CAMERA;
    const parsed: unknown = JSON.parse(raw);
    if (!parsed || typeof parsed !== "object") return DEFAULT_CAMERA;
    return asChoice((parsed as Record<string, unknown>)[host]);
  } catch {
    return DEFAULT_CAMERA;
  }
}

export function writeCameraParams(host: string, choice: CameraChoice) {
  try {
    const raw = localStorage.getItem(CAMERA_KEY);
    const parsed: unknown = raw ? JSON.parse(raw) : {};
    const next =
      parsed && typeof parsed === "object" ? { ...(parsed as Record<string, CameraChoice>) } : {};
    next[host] = { ...choice, saved: true };
    localStorage.setItem(CAMERA_KEY, JSON.stringify(next));
  } catch {
    // Keep the choice for this visit.
  }
}
