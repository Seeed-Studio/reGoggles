import { useEffect, useLayoutEffect, useRef, useState } from "react";
import { useLocation, useNavigate } from "react-router-dom";
import type { Messages } from "../i18n/zh";
import { previewText } from "../i18n/text";
import { useI18n } from "../i18n/useI18n";
import { bitrateQuality } from "../store/cameraParams";
import { cameraFlipCode, setCameraFlip } from "../client/device";
import { clockLabel, useElapsedSeconds } from "../store/captureClock";
import { useBoardStore } from "../store/useBoardStore";
import { usePreviewStore, type CameraTab } from "../store/usePreviewStore";
import { CaptureBar } from "./CaptureBar";
import { PageFrame } from "./PageFrame";

function qualityText(bitrate: number, t: Messages): string {
  return bitrateQuality(bitrate) === "high" ? t.preview.qualityHigh : t.preview.qualityLow;
}

export function PreviewPage() {
  const { t } = useI18n();
  const navigate = useNavigate();
  const location = useLocation();
  const opened = (location.state as { tab?: CameraTab } | null)?.tab;
  const cam0Ref = useRef<HTMLVideoElement>(null);
  const cam1Ref = useRef<HTMLVideoElement>(null);
  const pictureRef = useRef<HTMLElement>(null);
  const host = useBoardStore((state) => state.host);
  const camera2Present = useBoardStore((state) => state.facts?.camera2);
  const phase = usePreviewStore((state) => state.phase);
  const status = usePreviewStore((state) => state.status);
  const start = usePreviewStore((state) => state.start);
  const stop = usePreviewStore((state) => state.stop);
  const disconnect = usePreviewStore((state) => state.disconnect);
  const release = usePreviewStore((state) => state.release);
  const live = usePreviewStore((state) => state.live);
  const latencyMs = usePreviewStore((state) => state.latencyMs);
  const [tab, setTab] = useState<CameraTab>(
    opened === "camera1" || opened === "camera2" || opened === "dual" ? opened : "camera1",
  );
  const [full, setFull] = useState(false);
  const [flipping, setFlipping] = useState(false);
  const [flipNote, setFlipNote] = useState("");
  const recording = useBoardStore(
    (state) => state.recordStartedAt != null || state.facts?.recording === true,
  );
  const recordStartedAt = useBoardStore((state) => state.recordStartedAt);
  const recordSeconds = useElapsedSeconds(recording ? recordStartedAt : null);
  const [ratio, setRatio] = useState<number | null>(null);
  const [flashing, setFlashing] = useState(false);
  const flashTimer = useRef(0);
  const wasRecording = useRef(recording);
  const running = phase === "offering" || phase === "waiting" || phase === "playing";
  const fallbackRatio =
    live?.width != null && live.height != null && live.height > 0 ? live.width / live.height : 4 / 3;
  const stageRatio = (ratio ?? fallbackRatio) * (tab === "dual" ? 2 : 1);
  const hint =
    status.code === "idle" || status.code === "playing" || status.code === "notStreaming"
      ? ""
      : previewText(t, status);

  // A module can be unplugged while this page is open, and slot 1's camera is
  // the one that disappears. Staying on the camera 2 tab would leave a black
  // frame with no explanation, so fall back to camera 1 and say why.
  const slots = useBoardStore((state) => state.facts?.slots);
  const slot1 = slots?.find((slot) => slot.id === 1);
  const camera2Missing = camera2Present === false;
  // A seated slot whose camera is not listed yet is still registering.
  // It appears about a second after plug-in, without a reboot.
  const camera2NeedsBoot = camera2Missing && slot1 != null && slot1.status !== "absent";
  const slotNote = camera2NeedsBoot
    ? t.preview.camera2NeedsBoot
    : tab !== "camera1" && camera2Missing
      ? t.preview.camera2Missing
      : null;

  useEffect(() => {
    if (camera2Missing && tab !== "camera1") setTab("camera1");
  }, [camera2Missing, tab]);

  const begin = () => {
    void start({
      tab,
      cam0: cam0Ref.current,
      cam1: cam1Ref.current,
      startStream: true,
    });
  };

  // Entering a tab never calls stream.start. If that camera's webrtc sink is
  // already up, the picture attaches; otherwise the Preview button stays.
  // Recording must not be a dependency: capture.start keeps the webrtc sink,
  // and tearing the peer down is what makes the picture restart.
  useLayoutEffect(() => {
    setFlipNote("");
    void start({
      tab,
      cam0: cam0Ref.current,
      cam1: cam1Ref.current,
    });
  }, [host, tab, start]);

  useEffect(() => {
    const started = recording && !wasRecording.current;
    wasRecording.current = recording;
    if (!started) return;
    const current = usePreviewStore.getState().phase;
    if (current === "playing" || current === "offering" || current === "waiting") return;
    void start({
      tab,
      cam0: cam0Ref.current,
      cam1: cam1Ref.current,
      keepStream: true,
    });
  }, [recording, tab, start]);

  useEffect(
    () => () => {
      window.clearTimeout(flashTimer.current);
      disconnect();
      release(host);
    },
    [host, disconnect, release],
  );

  // The stage follows the decoded frame, so a 4:3 sensor does not sit in a
  // 16:9 box with wide black bars on both sides.
  useEffect(() => {
    setRatio(null);
    const video = tab === "camera2" ? cam1Ref.current : cam0Ref.current;
    if (!video) return;
    const read = () => {
      if (video.videoWidth > 0 && video.videoHeight > 0) {
        setRatio(video.videoWidth / video.videoHeight);
      }
    };
    read();
    video.addEventListener("loadedmetadata", read);
    video.addEventListener("resize", read);
    return () => {
      video.removeEventListener("loadedmetadata", read);
      video.removeEventListener("resize", read);
    };
  }, [tab, host]);

  useEffect(() => {
    const onFull = () => setFull(Boolean(document.fullscreenElement));
    document.addEventListener("fullscreenchange", onFull);
    return () => document.removeEventListener("fullscreenchange", onFull);
  }, []);

  const applyOrient = (code: number) => {
    const cams = tab === "dual" ? [0, 1] : [tab === "camera2" ? 1 : 0];
    if (flipping || cams.every((cam) => cameraFlipCode(live, cam) === code)) return;
    const recording = useBoardStore.getState().facts?.recording === true;
    setFlipping(true);
    setFlipNote("");
    void (async () => {
      let next = live;
      try {
        for (const cam of cams) {
          if (cameraFlipCode(next, cam) === code) continue;
          next = await setCameraFlip(host, {
            cam,
            hflip: (code & 1) !== 0,
            vflip: (code & 2) !== 0,
            viewCam: tab === "camera2" ? 1 : 0,
          });
          usePreviewStore.setState({ live: next });
        }
        if (recording) {
          setFlipNote(t.preview.flipHeld);
          return;
        }
        if (!running) return;
        await start({
          tab,
          cam0: cam0Ref.current,
          cam1: cam1Ref.current,
          forceRestart: true,
        });
      } catch {
        setFlipNote(t.errors.rejected(""));
      } finally {
        setFlipping(false);
      }
    })();
  };

  const toggleFull = () => {
    const node = pictureRef.current;
    if (!node) return;
    if (document.fullscreenElement) {
      void document.exitFullscreen();
      return;
    }
    void node.requestFullscreen();
  };

  return (
    <PageFrame chrome={false}>
      <div data-drawer-pane="preview" className="is-active">
      <div className="studio-web-preview-toolbar">
      <div className="drawer-camera-tabs camera-tabs">
        <button
          type="button"
          className={tab === "camera1" ? "is-active" : undefined}
          onClick={() => setTab("camera1")}
        >
          {t.preview.camera1}
        </button>
        <button
          type="button"
          className={tab === "camera2" ? "is-active" : undefined}
          disabled={camera2Missing}
          title={camera2Missing ? t.preview.camera2Missing : undefined}
          onClick={() => setTab("camera2")}
        >
          {t.preview.camera2}
        </button>
        <button
          type="button"
          className={tab === "dual" ? "is-active" : undefined}
          disabled={camera2Missing}
          title={camera2Missing ? t.preview.dualNeedsCamera2 : undefined}
          onClick={() => setTab("dual")}
        >
          {t.preview.dual}
        </button>
      </div>
      <div className="studio-web-preview-right">
        <div className="studio-web-orient-tabs" role="radiogroup" aria-label={t.preview.flip}>
          {([0, 1, 2, 3] as const).map((code) => (
            <button
              key={code}
              type="button"
              role="radio"
              aria-checked={cameraFlipCode(live, tab === "camera2" ? 1 : 0) === code}
              className={cameraFlipCode(live, tab === "camera2" ? 1 : 0) === code ? "is-active" : undefined}
              disabled={flipping}
              onClick={() => applyOrient(code)}
            >
              {code === 0
                ? t.preview.flipNormal
                : code === 1
                  ? t.preview.flipMirror
                  : code === 2
                    ? t.preview.flipTurn
                    : t.preview.flip180}
            </button>
          ))}
        </div>
        <button
          type="button"
          className="studio-web-preview-params"
          onClick={() =>
            navigate(
              tab === "dual"
                ? "/device/camera?cams=0,1"
                : tab === "camera2"
                  ? "/device/camera?cam=1"
                  : "/device/camera?cam=0",
            )
          }
        >
          <svg viewBox="0 0 256 256" aria-hidden="true">
            <path d="M40,88H73a32,32,0,0,0,62,0h81a8,8,0,0,0,0-16H135a32,32,0,0,0-62,0H40a8,8,0,0,0,0,16Zm64-24A16,16,0,1,1,88,80,16,16,0,0,1,104,64ZM216,168H199a32,32,0,0,0-62,0H40a8,8,0,0,0,0,16h97a32,32,0,0,0,62,0h17a8,8,0,0,0,0-16Zm-48,24a16,16,0,1,1,16-16A16,16,0,0,1,168,192Z" />
          </svg>
          <span>{t.deviceMenu.camera}</span>
        </button>
      </div>
      </div>
      {flipNote ? <p className="picture-flip-note">{flipNote}</p> : null}
      <section
        ref={pictureRef}
        className={`drawer-preview picture is-${tab}${tab === "dual" ? " is-dual" : ""}${tab === "camera2" ? " is-camera-two" : ""}${running ? " is-running" : ""}${flashing ? " is-flashing" : ""}`}
        style={{ ["--stage-ratio" as string]: String(stageRatio) }}
      >
        <div className="picture-feeds">
          <video
            ref={cam0Ref}
            className={tab === "camera2" ? "is-hidden" : undefined}
            autoPlay
            playsInline
            muted
          />
          <video
            ref={cam1Ref}
            className={tab === "camera1" ? "is-hidden" : undefined}
            autoPlay
            playsInline
            muted
          />
        </div>
        <i className="camera-flash" aria-hidden="true" />
        <span className="picture-mode" data-camera-label>
          <strong>
            {tab === "camera2" ? t.preview.camera2 : tab === "dual" ? t.preview.dual : t.preview.camera1}
          </strong>
          {phase === "playing" || phase === "offering" || phase === "waiting" || (live?.width != null && live.height != null) ? (
            <small>
              {[
                phase === "playing"
                  ? t.preview.live
                  : phase === "offering" || phase === "waiting"
                    ? t.preview.connecting
                    : null,
                live?.width != null && live.height != null ? `${live.width}×${live.height}` : null,
                live?.fps != null ? `${live.fps} fps` : null,
                live?.bitrate != null ? qualityText(live.bitrate, t) : null,
              ]
                .filter((bit): bit is string => Boolean(bit))
                .join(" · ")}
            </small>
          ) : null}
        </span>
        {recording ? (
          <span className="picture-live is-rec">
            <i aria-hidden="true" />
            {t.preview.rec} {clockLabel(recordSeconds)}
          </span>
        ) : phase === "playing" ? (
          <span className="picture-live is-on">
            <i aria-hidden="true" />
            {t.preview.live}
            {latencyMs != null ? ` · ${latencyMs} ms` : ""}
          </span>
        ) : phase === "offering" || phase === "waiting" ? (
          <span className="picture-live is-wait">
            <i aria-hidden="true" />
            {t.preview.connecting}
          </span>
        ) : null}
        {!running ? (
          <div className="picture-start">
            {hint ? (
              <p className={phase === "failed" || status.code === "noPicture" ? "status failed" : "status"}>{hint}</p>
            ) : null}
            <button type="button" className="picture-preview" onClick={() => void begin()}>
              <span className="picture-preview-play" aria-hidden="true">
                <svg viewBox="0 0 24 24">
                  <path d="M8 6.15c0-.72.78-1.16 1.42-.8l10.05 5.85c.66.38.66 1.22 0 1.6L9.42 18.65c-.64.36-1.42-.08-1.42-.8V6.15z" />
                </svg>
              </span>
              {t.preview.start}
            </button>
          </div>
        ) : null}
        <div className="picture-bar">
          {running && hint ? (
            <p className={status.code === "noPicture" ? "status failed" : "status"}>{hint}</p>
          ) : null}
          {running ? (
            <button
              type="button"
              className="picture-stop"
              onClick={stop}
            >
              <svg viewBox="0 0 24 24" aria-hidden="true">
                <rect x="7" y="7" width="10" height="10" rx="1.5" />
              </svg>
              {t.preview.stop}
            </button>
          ) : null}
          <button
            type="button"
            className="picture-icon"
            aria-label={full ? t.preview.exitFullscreen : t.preview.fullscreen}
            title={full ? t.preview.exitFullscreen : t.preview.fullscreen}
            onClick={toggleFull}
          >
            <svg viewBox="0 0 24 24" aria-hidden="true">
              {full ? (
                <path d="M9 4v5H4M15 4v5h5M9 20v-5H4M15 20v-5h5" />
              ) : (
                <path d="M4 9V4h5M20 9V4h-5M4 15v5h5M20 15v5h-5" />
              )}
            </svg>
          </button>
        </div>
      </section>
      {slotNote ? <p className="preview-dual-note">{slotNote}</p> : null}
      {tab === "dual" ? <p className="preview-dual-note">{t.preview.dualWarning}</p> : null}
      <div className="preview-facts">
        <span>
          <small>{t.preview.codec}</small>
          <b>{live?.codec ?? t.status.dash}</b>
        </span>
        <span>
          <small>{t.preview.bitrate}</small>
          <b>{live?.bitrate != null ? qualityText(live.bitrate, t) : t.status.dash}</b>
        </span>
        <span>
          <small>{t.preview.latency}</small>
          <b>{latencyMs != null ? `${latencyMs} ms` : t.status.dash}</b>
        </span>
      </div>
      <CaptureBar
        cams={tab === "dual" ? [0, 1] : tab === "camera2" ? [1] : [0]}
        onPhotoFlash={() => {
          window.clearTimeout(flashTimer.current);
          setFlashing(false);
          window.requestAnimationFrame(() => {
            setFlashing(true);
            flashTimer.current = window.setTimeout(() => setFlashing(false), 420);
          });
        }}
      />
      </div>
    </PageFrame>
  );
}
