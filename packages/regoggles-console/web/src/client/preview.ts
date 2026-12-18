import { OFFER_PORT } from "../model/board";
import { pageIsLocal } from "./http";
import { authHeader } from "./session";

/** libpeer skips m=video on the answer unless the offer has `a=ssrc:`. */
export function offerSdpForGlasses(raw: string | null | undefined): string {
  if (!raw) return "";
  const lines: string[] = [];
  let skipAudio = false;
  for (const line of sdpLines(raw)) {
    if (line.startsWith("m=")) skipAudio = line.startsWith("m=audio");
    if (!skipAudio) lines.push(line);
  }
  let inVideo = false;
  let hasSsrc = false;
  let videoEnd = lines.length;
  for (let i = 0; i < lines.length; i += 1) {
    if (lines[i].startsWith("m=")) {
      if (inVideo) {
        videoEnd = i;
        break;
      }
      inVideo = lines[i].startsWith("m=video");
      hasSsrc = false;
    }
    if (inVideo && lines[i].startsWith("a=ssrc:")) hasSsrc = true;
  }
  if (inVideo && !hasSsrc) lines.splice(videoEnd, 0, "a=ssrc:1 cname:regoggles");
  return joinSdp(lines);
}

/** Phone offer is recvonly. libpeer answers video `a=sendrecv`. */
export function answerSdpForPhone(raw: string | null | undefined): string {
  if (!raw) return "";
  let inVideo = false;
  return joinSdp(
    sdpLines(raw).map((line) => {
      if (line.startsWith("m=")) inVideo = line.startsWith("m=video");
      if (inVideo && /^a=(sendrecv|recvonly)$/.test(line)) return "a=sendonly";
      return line;
    }),
  );
}

export type PreviewSignal = "offering" | "waiting" | "iceFailed";

export class BoardError extends Error {
  constructor(
    readonly code: "noOffer" | "noAnswer" | "unreachable",
    readonly host = "",
  ) {
    super(code);
    this.name = "BoardError";
  }
}

export interface PreviewConnection {
  close(): void;
  stats(): Promise<{ latencyMs: number | null; framesDecoded: number }>;
}

export interface ConnectPreviewOptions {
  host: string;
  video: HTMLVideoElement;
  signal: AbortSignal;
  onStatus: (status: PreviewSignal) => void;
  onPlaying: () => void;
  offerPort?: number;
}

/**
 * Receiver posts an SDP offer to the glasses and plays the answer.
 * Closing this connection does not stop recording on the device.
 */
export async function connectPreview(
  options: ConnectPreviewOptions,
): Promise<PreviewConnection> {
  const { host, video, signal, onStatus, onPlaying, offerPort = OFFER_PORT } = options;
  const pc = new RTCPeerConnection({
    iceServers: [],
    bundlePolicy: "max-bundle",
    rtcpMuxPolicy: "require",
  });
  let closed = false;
  let frameHandle = 0;
  let markPlaying = () => {};

  const close = () => {
    if (closed) return;
    closed = true;
    if (frameHandle && "cancelVideoFrameCallback" in video) {
      video.cancelVideoFrameCallback(frameHandle);
    }
    video.removeEventListener("resize", markPlaying);
    video.removeEventListener("loadeddata", markPlaying);
    video.removeEventListener("playing", markPlaying);
    for (const sender of pc.getSenders()) sender.track?.stop();
    video.srcObject = null;
    pc.close();
  };

  const stats = async () => {
    if (closed) return { latencyMs: null, framesDecoded: 0 };
    try {
      const report = await pc.getStats();
      return {
        latencyMs: latencyMsFromStats(report),
        framesDecoded: framesDecodedFromStats(report),
      };
    } catch {
      return { latencyMs: null, framesDecoded: 0 };
    }
  };

  const stopIfAborted = () => {
    if (!signal.aborted) return;
    close();
    throw new DOMException("stopped", "AbortError");
  };

  try {
    markPlaying = () => {
      if (closed || (video.videoWidth <= 0 && video.readyState < 2)) return;
      onPlaying();
    };
    const dummy = dummyOfferTrack();
    const dummyIds = dummy.ids;
    pc.addEventListener("track", (event) => {
      if (closed || event.track.kind !== "video") return;
      if (dummyIds.has(event.track.id)) return;
      keepReceiverNearLive(event.receiver);
      const stream = event.streams[0] ?? new MediaStream([event.track]);
      video.srcObject = stream;
      video.muted = true;
      onStatus("waiting");
      void video.play().catch(() => undefined);
      if ("requestVideoFrameCallback" in video) {
        frameHandle = video.requestVideoFrameCallback(() => markPlaying());
      }
      markPlaying();
    });
    pc.addEventListener("iceconnectionstatechange", () => {
      if (closed) return;
      const state = pc.iceConnectionState;
      if (state === "failed" || state === "disconnected") {
        onStatus("iceFailed");
      }
    });
    video.addEventListener("resize", markPlaying);
    video.addEventListener("loadeddata", markPlaying);
    video.addEventListener("playing", markPlaying);

    // Firmware libpeer only starts sending after the offer has a real video
    // track (the on-device page uses a 160×90 canvas). Recvonly + fake SSRC
    // is enough for an answer, but this build does not emit RTP for it.
    for (const track of dummy.stream.getVideoTracks()) pc.addTrack(track, dummy.stream);
    pc.createDataChannel("ctl");

    onStatus("offering");
    const iceDone = waitForIce(pc);
    const offer = await pc.createOffer({ offerToReceiveAudio: false });
    await pc.setLocalDescription(offer);
    await iceDone;
    stopIfAborted();

    const sdp = rewriteOfferForBoard(
      offerSdpForGlasses(pc.localDescription?.sdp ?? offer.sdp),
      host,
    );
    if (!sdp) throw new BoardError("noOffer");
    const answer = answerSdpForPhone(await postOffer(host, sdp, signal, offerPort));
    stopIfAborted();
    if (!answer) throw new BoardError("noAnswer");
    try {
      await pc.setRemoteDescription({ type: "answer", sdp: answer });
    } catch (error) {
      const detail = error instanceof Error ? error.message : String(error);
      throw new BoardError("noAnswer", detail);
    }
    onStatus("waiting");
    return { close, stats };
  } catch (error) {
    close();
    throw error;
  }
}

type StatRow = {
  type: string;
  kind?: string;
  mediaType?: string;
  currentRoundTripTime?: number;
  roundTripTime?: number;
  state?: string;
  nominated?: boolean;
  totalProcessingDelay?: number;
  framesDecoded?: number;
  jitterBufferDelay?: number;
  jitterBufferEmittedCount?: number;
};

/** Receive-side estimate: jitter/decode delay plus half the ICE RTT. */
export function latencyMsFromStats(report: RTCStatsReport): number | null {
  let rtt = 0;
  let nominatedRtt: number | null = null;
  let processing: number | null = null;
  let jitter: number | null = null;
  for (const item of report.values()) {
    const stat = item as StatRow;
    if (stat.type === "candidate-pair" && typeof stat.currentRoundTripTime === "number") {
      if (stat.nominated === true) nominatedRtt = stat.currentRoundTripTime;
      if (stat.nominated === true || stat.state === "succeeded") {
        rtt = Math.max(rtt, stat.currentRoundTripTime);
      }
    }
    if (stat.type === "remote-inbound-rtp" && typeof stat.roundTripTime === "number") {
      rtt = Math.max(rtt, stat.roundTripTime);
    }
    if (stat.type !== "inbound-rtp") continue;
    if (stat.kind !== "video" && stat.mediaType !== "video") continue;
    if (
      typeof stat.totalProcessingDelay === "number" &&
      typeof stat.framesDecoded === "number" &&
      stat.framesDecoded > 0
    ) {
      processing = stat.totalProcessingDelay / stat.framesDecoded;
    }
    if (
      typeof stat.jitterBufferDelay === "number" &&
      typeof stat.jitterBufferEmittedCount === "number" &&
      stat.jitterBufferEmittedCount > 0
    ) {
      jitter = stat.jitterBufferDelay / stat.jitterBufferEmittedCount;
    }
  }
  const oneWay = (nominatedRtt ?? (rtt > 0 ? rtt : 0)) / 2;
  const local = processing ?? jitter;
  if (local == null && oneWay === 0) return null;
  return Math.max(1, Math.round(((local ?? 0) + oneWay) * 1000));
}

export function framesDecodedFromStats(report: RTCStatsReport): number {
  let frames = 0;
  for (const item of report.values()) {
    const stat = item as StatRow;
    if (stat.type !== "inbound-rtp") continue;
    if (stat.kind !== "video" && stat.mediaType !== "video") continue;
    if (typeof stat.framesDecoded === "number") frames += stat.framesDecoded;
  }
  return frames;
}

interface LatencyHint {
  jitterBufferTarget?: number | null;
  playoutDelayHint?: number | null;
}

/**
 * The browser keeps a jitter buffer before it shows a frame. On the glasses
 * link, one hop away, ask for the smallest one. Older browsers use the old
 * name; others ignore this.
 */
function keepReceiverNearLive(receiver: RTCRtpReceiver): void {
  const hint = receiver as unknown as LatencyHint;
  try {
    if ("jitterBufferTarget" in hint) {
      hint.jitterBufferTarget = 0;
    } else if ("playoutDelayHint" in hint) {
      hint.playoutDelayHint = 0;
    }
  } catch {
    // A browser that rejects the value keeps its default buffer.
  }
}

function dummyOfferTrack(): { stream: MediaStream; ids: Set<string> } {
  const canvas = document.createElement("canvas");
  canvas.width = 160;
  canvas.height = 90;
  const ctx = canvas.getContext("2d");
  if (ctx) {
    ctx.fillStyle = "#111";
    ctx.fillRect(0, 0, canvas.width, canvas.height);
  }
  const stream = canvas.captureStream(1);
  return { stream, ids: new Set(stream.getVideoTracks().map((track) => track.id)) };
}

function waitForIce(pc: RTCPeerConnection): Promise<void> {
  return new Promise((resolve) => {
    // Glasses signaling is one POST, no trickle. Finishing on the first
    // host candidate often sends only 127.0.0.1 from a local preview page.
    const timer = window.setTimeout(finish, 2000);
    const onGathering = () => {
      if (pc.iceGatheringState === "complete") finish();
    };
    function finish() {
      window.clearTimeout(timer);
      pc.removeEventListener("icegatheringstatechange", onGathering);
      resolve();
    }
    pc.addEventListener("icegatheringstatechange", onGathering);
    if (pc.iceGatheringState === "complete") finish();
  });
}

function sleep(ms: number, signal: AbortSignal): Promise<void> {
  return new Promise((resolve, reject) => {
    if (signal.aborted) {
      reject(new DOMException("stopped", "AbortError"));
      return;
    }
    const timer = window.setTimeout(() => {
      signal.removeEventListener("abort", onAbort);
      resolve();
    }, ms);
    const onAbort = () => {
      window.clearTimeout(timer);
      reject(new DOMException("stopped", "AbortError"));
    };
    signal.addEventListener("abort", onAbort, { once: true });
  });
}

async function postOfferOnce(
  host: string,
  sdp: string,
  signal: AbortSignal,
  offerPort: number,
): Promise<string> {
  const localPage = pageIsLocal();
  let response: Response;
  try {
    response = localPage
      ? await fetch(`/offer?board=${encodeURIComponent(host)}&port=${offerPort}`, {
          method: "POST",
          headers: {
            "content-type": "application/sdp",
            "x-board-host": host,
            "x-board-port": String(offerPort),
            ...(authHeader(host) ? { authorization: authHeader(host) as string } : {}),
          },
          body: sdp,
          signal,
        })
      : // Served from the glasses (port 80), so :8090/:8091 is another origin.
        // The signaling port answers POST with `Access-Control-Allow-Origin: *`
        // but 404s OPTIONS: any custom header (content-type, authorization)
        // triggers a preflight and fails. Same plain POST as the on-device
        // console; the port has no auth to send.
        await fetch(`http://${host}:${offerPort}/offer`, {
          method: "POST",
          body: sdp,
          signal,
        });
  } catch (error) {
    if (error instanceof DOMException && error.name === "AbortError") throw error;
    throw new BoardError("unreachable", `${host}:${offerPort}`);
  }
  const text = await response.text();
  if (response.status === 502) throw new BoardError("unreachable", `${host}:${offerPort}`);
  if (!response.ok || !text.includes("v=0")) {
    throw new BoardError("noAnswer");
  }
  return rewriteAnswer(text, host);
}

/** camerad returns before webrtcd binds 8090/8091; retry the first refused offers. */
async function postOffer(
  host: string,
  sdp: string,
  signal: AbortSignal,
  offerPort: number,
): Promise<string> {
  const deadline = Date.now() + 12000;
  while (true) {
    try {
      return await postOfferOnce(host, sdp, signal, offerPort);
    } catch (error) {
      if (error instanceof DOMException && error.name === "AbortError") throw error;
      if (!(error instanceof BoardError) || error.code !== "unreachable") throw error;
      if (Date.now() >= deadline) throw error;
      await sleep(400, signal);
    }
  }
}

function sdpLines(raw: string): string[] {
  return raw
    .replace(/\r\n/g, "\n")
    .replace(/\r/g, "\n")
    .split("\n")
    .map((line) => line.trim())
    .filter((line) => line.length > 0)
    .filter((line) => /^[vosiuepcbtrzka]=/i.test(line) || line.startsWith("m="));
}

function joinSdp(lines: string[]): string {
  return lines.length ? `${lines.join("\r\n")}\r\n` : "";
}

function candidateIp(line: string): string | null {
  if (!line.startsWith("a=candidate:")) return null;
  const ip = line.split(/\s+/)[4];
  return ip ?? null;
}

function lanIpForBoard(lines: string[], boardHost: string): string | null {
  const prefix = boardHost.split(".").slice(0, 3).join(".");
  const ips = lines
    .filter((line) => line.includes(" typ host"))
    .map(candidateIp)
    .filter((ip): ip is string => Boolean(ip));
  const sameLan = ips.find((ip) => ip.startsWith(`${prefix}.`) && ip !== boardHost);
  if (sameLan) return sameLan;
  return ips.find((ip) => /^\d+\.\d+\.\d+\.\d+$/.test(ip) && !ip.startsWith("127.")) ?? null;
}

/** Local preview runs on 127.0.0.1; libpeer cannot send RTP there. */
function rewriteOfferForBoard(sdp: string, boardHost: string): string {
  const lines = sdpLines(sdp);
  const lan = lanIpForBoard(lines, boardHost);
  if (!lan) return joinSdp(lines);
  return joinSdp(
    lines.map((line) => {
      let next = line.replaceAll("127.0.0.1", lan);
      if (line.startsWith("a=candidate:") && /\.local(?:\s|$)/.test(line)) {
        next = next.replace(/(\s)([^\s]+\.local)(\s)/, `$1${lan}$3`);
      }
      return next;
    }),
  );
}

function rewriteAnswer(answer: string, host: string): string {
  const lines = sdpLines(answer).map((line) => {
    if (line.startsWith("c=IN IP4 ") && !line.includes(".")) {
      return `c=IN IP4 ${host}`;
    }
    if (!line.startsWith("a=candidate:")) return line;
    return line
      .replace(/\s0\.0\.0\.0\s/, ` ${host} `)
      .replace(/\sUDP\s/i, " udp ")
      .replace(/\sTCP\s/i, " tcp ");
  });
  return joinSdp(lines);
}
