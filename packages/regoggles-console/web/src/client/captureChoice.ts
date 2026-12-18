const CAPTURE_KEY = "regoggles.captureTypes";

export interface CaptureChoice {
  camera1: boolean;
  camera2: boolean;
  imu: boolean;
  /** Written into the next recording only when Camera 2 is not in that session. */
  tof: boolean;
}

const empty: CaptureChoice = { camera1: true, camera2: true, imu: true, tof: false };

export function readCaptureChoice(host: string): CaptureChoice {
  try {
    const raw = localStorage.getItem(CAPTURE_KEY);
    if (!raw) return empty;
    const parsed: unknown = JSON.parse(raw);
    if (!parsed || typeof parsed !== "object") return empty;
    const row = (parsed as Record<string, unknown>)[host];
    if (!row || typeof row !== "object") return empty;
    const body = row as Record<string, unknown>;
    return {
      camera1: body.camera1 !== false,
      camera2: body.camera2 !== false,
      imu: body.imu !== false,
      // Depth is decided when this recording starts, from the cameras in that
      // session. A saved Camera 2 preference does not turn the option off.
      tof: body.tof === true,
    };
  } catch {
    return empty;
  }
}

/** The previewed cameras that are also ticked on the capture types page. */
export function recordCams(host: string, cams: number[]): number[] {
  const choice = readCaptureChoice(host);
  return cams.filter((cam) => (cam === 1 ? choice.camera2 : choice.camera1));
}

/** Depth is one decision: chosen, seated, and this session has no external camera. */
export function sessionTof(host: string, cams: number[], tofPresent: boolean) {
  const chosen = readCaptureChoice(host).tof && tofPresent;
  const external = recordCams(host, cams).includes(1);
  return { record: chosen && !external, skipped: chosen && external };
}

export function writeCaptureChoice(host: string, choice: CaptureChoice) {
  try {
    const raw = localStorage.getItem(CAPTURE_KEY);
    const parsed: unknown = raw ? JSON.parse(raw) : {};
    const next =
      parsed && typeof parsed === "object" ? { ...(parsed as Record<string, CaptureChoice>) } : {};
    next[host] = choice;
    localStorage.setItem(CAPTURE_KEY, JSON.stringify(next));
  } catch {
    // Keep the choice for this visit.
  }
}
