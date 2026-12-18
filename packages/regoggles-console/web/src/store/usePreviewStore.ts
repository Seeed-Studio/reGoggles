import { create } from "zustand";
import {
  readCameraStatus,
  startCameraStreamMains,
  stopCameraStream,
  type CameraLive,
} from "../client/device";
import { DeviceHttpError } from "../client/http";
import { BoardError, connectPreview, type PreviewConnection } from "../client/preview";
import type { PreviewNotice } from "../model/preview";
import { isBoardHost } from "../model/board";
import { mainsMismatch, previewOffer, readCameraParams } from "./cameraParams";
import { useBoardStore } from "./useBoardStore";

export type PreviewPhase = "idle" | "offering" | "waiting" | "playing" | "failed";
export type CameraTab = "camera1" | "camera2" | "dual";

export interface PreviewTargets {
  tab?: CameraTab;
  cam0?: HTMLVideoElement | null;
  cam1?: HTMLVideoElement | null;
  keepStream?: boolean;
  forceRestart?: boolean;
  /** The user asked for a stream (Start, flip). Without it the page only
   * attaches to a stream that is already running. */
  startStream?: boolean;
}

interface PreviewState {
  phase: PreviewPhase;
  status: PreviewNotice;
  live: CameraLive | null;
  latencyMs: number | null;
  start: (targets: PreviewTargets) => Promise<void>;
  /** Drop the preview peers; the glasses stream keeps running. */
  disconnect: () => void;
  /** Stop button: drop the peers and stop the stream. */
  stop: () => void;
  /** Leaving the page: stop the stream only if this page started it. */
  release: (host: string) => void;
}

let connections: PreviewConnection[] = [];
let controller: AbortController | null = null;
let ticket = 0;
// Host whose stream this page started. Another client's stream (the app,
// the device console, a capture) is left running when the page closes.
let ownedHost: string | null = null;
let statsTimer: ReturnType<typeof setInterval> | null = null;
let stallTimer: ReturnType<typeof setTimeout> | null = null;

function stopStats() {
  if (statsTimer == null) return;
  clearInterval(statsTimer);
  statsTimer = null;
}

function stopStall() {
  if (stallTimer == null) return;
  clearTimeout(stallTimer);
  stallTimer = null;
}

function startStats(current: number, set: (partial: Partial<PreviewState>) => void) {
  stopStats();
  stopStall();
  const tick = async () => {
    if (current !== ticket) return;
    let latencyMs: number | null = null;
    let frames = 0;
    for (const connection of connections) {
      const snapshot = await connection.stats();
      if (snapshot.latencyMs != null) {
        latencyMs = latencyMs == null ? snapshot.latencyMs : Math.max(latencyMs, snapshot.latencyMs);
      }
      frames += snapshot.framesDecoded;
    }
    if (current !== ticket) return;
    if (frames > 0) {
      stopStall();
      set({ phase: "playing", status: { code: "playing" }, latencyMs });
      return;
    }
    set({ latencyMs });
  };
  void tick();
  statsTimer = setInterval(() => void tick(), 1000);
  stallTimer = setTimeout(() => {
    if (usePreviewStore.getState().phase === "waiting") {
      set({ status: { code: "noPicture" } });
    }
  }, 8000);
}

function failureStatus(error: unknown): PreviewNotice {
  if (error instanceof DOMException && error.name === "AbortError") return { code: "stopped" };
  if (error instanceof BoardError) {
    if (error.code === "unreachable") return { code: "unreachable", host: error.host };
    if (error.host) return { code: "failed", detail: error.host };
    return { code: error.code };
  }
  if (error instanceof DeviceHttpError) {
    return { code: "failed", detail: error.detail || error.code };
  }
  if (error instanceof Error && error.message) {
    return { code: "failed", detail: error.message.slice(0, 160) };
  }
  return { code: "failed" };
}

function camsFor(tab: CameraTab): number[] {
  if (tab === "camera2") return [1];
  if (tab === "dual") return [0, 1];
  return [0];
}

/** Firmware only sets `webrtc` while that camera's sink is up (`camerad.c`). */
function streamReady(live: CameraLive, cams: number[]): boolean {
  if (!live.running) return false;
  return cams.every((id) => {
    if (!live.activeCams.includes(id)) return false;
    if (id === 0) return live.webrtc0;
    if (id === 1) return live.webrtc1;
    return false;
  });
}

function sessionsFor(
  tab: CameraTab,
  live: CameraLive,
  targets: PreviewTargets,
): { video: HTMLVideoElement; offerPort: number }[] {
  if (tab === "camera2") {
    return targets.cam1 ? [{ video: targets.cam1, offerPort: live.webrtcPort1 }] : [];
  }
  if (tab === "dual") {
    const sessions: { video: HTMLVideoElement; offerPort: number }[] = [];
    if (targets.cam0) sessions.push({ video: targets.cam0, offerPort: live.webrtcPort0 });
    if (targets.cam1) sessions.push({ video: targets.cam1, offerPort: live.webrtcPort1 });
    return sessions;
  }
  return targets.cam0 ? [{ video: targets.cam0, offerPort: live.webrtcPort0 }] : [];
}

function closeConnections() {
  stopStats();
  stopStall();
  for (const connection of connections) connection.close();
  connections = [];
}

function connectSessions(
  host: string,
  live: CameraLive,
  targets: PreviewTargets,
  signal: AbortSignal,
  current: number,
  set: (partial: Partial<PreviewState> | ((state: PreviewState) => Partial<PreviewState>)) => void,
): Promise<void> {
  const tab = targets.tab ?? "camera1";
  const sessions = sessionsFor(tab, live, targets);
  if (sessions.length === 0) {
    set({ phase: "failed", status: { code: "noElement" }, live: null, latencyMs: null });
    return Promise.resolve();
  }
  return Promise.all(
    sessions.map((session) =>
      connectPreview({
        host,
        video: session.video,
        signal,
        offerPort: session.offerPort,
        onStatus: (code) => {
          if (current !== ticket) return;
          set({ status: { code } });
        },
        onPlaying: () => {
          if (current !== ticket) return;
          set({ phase: "playing", status: { code: "playing" } });
        },
      }),
    ),
  ).then((next) => {
    if (current !== ticket) {
      for (const connection of next) connection.close();
      return;
    }
    connections = next;
    startStats(current, set);
    set((state) =>
      state.phase === "playing" ? state : { phase: "waiting", status: { code: "waiting" } },
    );
  });
}

export const usePreviewStore = create<PreviewState>((set) => ({
  phase: "idle",
  status: { code: "idle" },
  live: null,
  latencyMs: null,
  start: async (targets) => {
    const tab = targets.tab ?? "camera1";
    const current = ++ticket;
    controller?.abort();
    closeConnections();

    const host = useBoardStore.getState().host.trim();
    if (!isBoardHost(host)) {
      set({ phase: "failed", status: { code: "badHost" }, live: null, latencyMs: null });
      return;
    }

    const abort = new AbortController();
    controller = abort;
    try {
      const wanted = camsFor(tab);
      const recording =
        targets.keepStream === true ||
        useBoardStore.getState().facts?.recording === true;
      let live: CameraLive;
      let restarted = false;
      const offer = previewOffer(readCameraParams(host), tab);
      const bringUp = async () => {
        await stopCameraStream(host).catch(() => undefined);
        const next = await startCameraStreamMains(host, {
          cams: offer.cams,
          mains: offer.mains,
          viewCam: offer.viewCam,
        });
        ownedHost = host;
        return next;
      };
      const userAsked = targets.startStream === true || targets.forceRestart === true;
      if (!userAsked && !recording) {
        set({
          phase: "idle",
          status: { code: "notStreaming" },
          latencyMs: null,
        });
      }
      if (userAsked) {
        set({ phase: "offering", status: { code: "offering" }, latencyMs: null });
      }
      if (recording) {
        live = await readCameraStatus(host, offer.viewCam);
      } else if (userAsked) {
        live = await bringUp();
      } else {
        const existing = await readCameraStatus(host, offer.viewCam).catch(() => null);
        if (existing && streamReady(existing, wanted) && !mainsMismatch(existing, offer.mains)) {
          live = existing;
        } else if (existing && streamReady(existing, wanted) && mainsMismatch(existing, offer.mains)) {
          live = await bringUp();
        } else {
          if (current !== ticket) return;
          set({
            phase: "idle",
            status: { code: "notStreaming" },
            live: existing,
            latencyMs: null,
          });
          return;
        }
      }
      if (current !== ticket) return;
      set({ phase: "offering", status: { code: "offering" }, live, latencyMs: null });
      const connect = () => connectSessions(host, live, targets, abort.signal, current, set);
      try {
        await connect();
      } catch (error) {
        // camera.status can still say the webrtc sink is up after that
        // process has exited, so :8090 refuses and the page sits on
        // "connecting" until the offer retries run out. Start it again once,
        // and only when this page was asked to run the camera.
        const refused =
          error instanceof BoardError && error.code === "unreachable";
        if (recording || restarted || !refused || !userAsked || current !== ticket) {
          throw error;
        }
        restarted = true;
        live = await bringUp();
        if (current !== ticket) return;
        set({ live });
        await connect();
      }
    } catch (error) {
      if (current !== ticket) return;
      closeConnections();
      set({ phase: "failed", status: failureStatus(error), live: null, latencyMs: null });
    }
  },
  disconnect: () => {
    ticket += 1;
    controller?.abort();
    controller = null;
    closeConnections();
    set({ phase: "idle", status: { code: "idle" }, latencyMs: null });
  },
  stop: () => {
    const host = useBoardStore.getState().host.trim();
    const recording = useBoardStore.getState().facts?.recording === true;
    usePreviewStore.getState().disconnect();
    if (isBoardHost(host) && !recording) {
      void stopCameraStream(host).catch(() => undefined);
    }
    ownedHost = null;
    set({ live: null });
  },
  release: (host) => {
    // The peers are already closed by the page's disconnect; this runs after
    // a new host may have attached, so it only touches `host`'s stream.
    if (ownedHost !== host) return;
    ownedHost = null;
    const recording = useBoardStore.getState().facts?.recording === true;
    if (isBoardHost(host) && !recording) {
      void stopCameraStream(host).catch(() => undefined);
    }
  },
}));
