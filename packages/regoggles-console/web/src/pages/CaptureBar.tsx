import { useEffect, useRef, useState, type ReactNode } from "react";
import { useNavigate } from "react-router-dom";
import { recordCams, sessionTof } from "../client/captureChoice";
import {
  readCaptureStatus,
  startAudioCapture,
  startCameraRecord,
  stopCapture,
  takePhoto,
  type CaptureAction,
} from "../client/device";
import { noticeText } from "../i18n/text";
import { useI18n } from "../i18n/useI18n";
import { clockLabel, useElapsedSeconds } from "../store/captureClock";
import { releaseCaptureIntent, useBoardStore } from "../store/useBoardStore";
import { Notice } from "./PageFrame";

const CONFIRM_MS = 15_000;
const CONFIRM_POLL_MS = 500;

const actions: {
  action: CaptureAction;
  icon: ReactNode;
}[] = [
  {
    action: "photo",
    icon: (
      <svg viewBox="0 0 24 24" aria-hidden="true">
        <path d="M4 8h4l2-3h4l2 3h4v11H4z" />
        <circle cx="12" cy="13" r="4" />
      </svg>
    ),
  },
  {
    action: "record",
    icon: (
      <svg viewBox="0 0 24 24" aria-hidden="true">
        <rect x="3" y="6" width="13" height="12" rx="2" />
        <path d="m16 10 5-3v10l-5-3z" />
      </svg>
    ),
  },
  {
    action: "audio",
    icon: (
      <svg viewBox="0 0 24 24" aria-hidden="true">
        <rect x="9" y="3" width="6" height="12" rx="3" />
        <path d="M5 11a7 7 0 0 0 14 0M12 18v3M8 21h8" />
      </svg>
    ),
  },
];

export function CaptureBar({
  cams = [0],
  onPhotoFlash,
}: {
  cams?: number[];
  onPhotoFlash?: () => void;
}) {
  const navigate = useNavigate();
  const [saved, setSaved] = useState<"photo" | "record" | "audio" | null>(null);
  const onSaved = (kind: "photo" | "record" | "audio" | null) => setSaved(kind);
  const host = useBoardStore((state) => state.host);
  const facts = useBoardStore((state) => state.facts);
  const patchFacts = useBoardStore((state) => state.patchFacts);
  const beginRecord = useBoardStore((state) => state.beginRecord);
  const endRecord = useBoardStore((state) => state.endRecord);
  const beginAudio = useBoardStore((state) => state.beginAudio);
  const endAudio = useBoardStore((state) => state.endAudio);
  const recordStartedAt = useBoardStore((state) => state.recordStartedAt);
  const audioStartedAt = useBoardStore((state) => state.audioStartedAt);
  const { t } = useI18n();
  const [busy, setBusy] = useState(false);
  const [photoGlow, setPhotoGlow] = useState(false);
  const glowTimer = useRef<number>(0);
  const recordOn = useRef(false);
  const audioOn = useRef(false);
  const pendingRef = useRef<{ kind: "record" | "audio"; on: boolean } | null>(null);
  const [pending, setPending] = useState<{ kind: "record" | "audio"; on: boolean } | null>(null);
  const [error, setError] = useState<string | null>(null);
  const recording = recordStartedAt != null || facts?.recording === true;
  const recordingAudio = audioStartedAt != null || facts?.recordingAudio === true;
  const recordSeconds = useElapsedSeconds(recording ? recordStartedAt : null);
  const audioSeconds = useElapsedSeconds(recordingAudio ? audioStartedAt : null);
  recordOn.current = recording;
  audioOn.current = recordingAudio;

  useEffect(() => () => window.clearTimeout(glowTimer.current), []);

  useEffect(() => {
    setBusy(false);
    pendingRef.current = null;
    setPending(null);
    setPhotoGlow(false);
    window.clearTimeout(glowTimer.current);
    setSaved(null);
    setError(null);
  }, [host]);

  const cameraName =
    cams.includes(0) && cams.includes(1)
      ? null
      : cams.includes(1)
        ? t.preview.camera2
        : t.preview.camera1;

  const copy = (action: CaptureAction) => {
    if (action === "photo") {
      return {
        label: t.console.photo,
        hint: cameraName ? t.console.photoHint : t.console.dualPhoto,
        running: false,
        className: photoGlow ? "is-confirmed is-shooting" : undefined,
      };
    }
    if (pending?.kind === action) {
      return {
        label: pending.on ? t.console.captureStarting : t.console.captureStopping,
        hint: t.console.captureWait,
        running: pending.on,
        className: pending.on ? "is-running is-pending" : "is-pending",
      };
    }
    if (action === "record") {
      return {
        label: recording ? t.console.stopRecord : t.console.record,
        hint: recording ? clockLabel(recordSeconds) : cameraName ? t.console.recordHint : t.console.dualRecord,
        running: recording,
        className: recording ? "is-running" : undefined,
      };
    }
    return {
      label: recordingAudio ? t.console.stopAudio : t.console.audio,
      hint: recordingAudio ? clockLabel(audioSeconds) : t.console.audioHint,
      running: recordingAudio,
      className: recordingAudio ? "is-running" : undefined,
    };
  };

  const onAction = (action: CaptureAction) => {
    if (action === "photo") {
      if (busy || pendingRef.current || recording || recordingAudio) return;
      setError(null);
      setBusy(true);
      setPhotoGlow(true);
      onPhotoFlash?.();
      onSaved?.("photo");
      window.clearTimeout(glowTimer.current);
      glowTimer.current = window.setTimeout(() => setPhotoGlow(false), 900);
      // One photo per camera, one after the other: the glasses take one
      // camera per call and briefly pause that camera's stream.
      const shotCams = cams.length > 0 ? cams : [0];
      void shotCams
        .reduce<Promise<{ file: string } | null>>(
          (previous, cam) => previous.then(() => takePhoto(host, cam)),
          Promise.resolve(null),
        )
        .catch((caught: unknown) => {
          onSaved?.(null);
          setError(noticeText(t, caught));
        })
        .finally(() => {
          setBusy(false);
        });
      return;
    }
    if (action !== "record" && action !== "audio") return;
    if (busy || pendingRef.current) return;
    if (action === "record" && audioOn.current) return;
    if (action === "audio" && recordOn.current) return;
    if (action === "record" && !recordOn.current && recordCams(host, cams).length === 0) {
      setError(t.deviceMenu.captureNoCamera);
      return;
    }
    setError(null);
    setSaved(null);
    const target = { kind: action, on: action === "record" ? !recordOn.current : !audioOn.current };
    pendingRef.current = target;
    setPending(target);
    if (target.kind === "record") {
      if (target.on) beginRecord();
      else endRecord();
    } else if (target.on) beginAudio();
    else endAudio();
    void send(target);
  };

  // The button stays locked until capture.status says the glasses really
  // started or closed the session; a second click before that is what made
  // start and stop cross.
  const send = async (target: { kind: "record" | "audio"; on: boolean }) => {
    const revert = () => {
      if (target.kind === "record") {
        if (target.on) endRecord();
        else beginRecord();
      } else if (target.on) endAudio();
      else beginAudio();
    };
    try {
      if (target.on) {
        if (target.kind === "record") {
          await startCameraRecord(host, cams, {
            imu1: facts?.imu1 === true,
            tofPresent: facts?.tof === true,
          });
        } else {
          await startAudioCapture(host);
        }
      } else {
        await stopCapture(host);
      }
      const reached = (live: { recording: boolean; recordingAudio: boolean }) =>
        target.on
          ? target.kind === "record"
            ? live.recording
            : live.recordingAudio
          : !live.recording && !live.recordingAudio;
      const deadline = Date.now() + CONFIRM_MS;
      let live = await readCaptureStatus(host).catch(() => null);
      while (!(live && reached(live)) && Date.now() < deadline) {
        await new Promise((resolve) => window.setTimeout(resolve, CONFIRM_POLL_MS));
        if (pendingRef.current !== target) return;
        live = await readCaptureStatus(host).catch(() => null);
      }
      if (pendingRef.current !== target) return;
      if (live) {
        releaseCaptureIntent();
        patchFacts({
          recording: live.recording,
          recordingAudio: live.recordingAudio,
          ...(live.elapsedS != null ? { captureElapsedS: live.elapsedS } : {}),
        });
      }
      if (live && reached(live)) {
        if (!target.on) setSaved(target.kind);
      } else {
        if (!live) revert();
        setError(t.console.captureNotConfirmed);
      }
    } catch (caught) {
      if (pendingRef.current !== target) return;
      revert();
      setError(noticeText(t, caught));
    } finally {
      if (pendingRef.current === target) {
        pendingRef.current = null;
        setPending(null);
      }
    }
  };

  return (
    <>
      <div className="drawer-capture-block">
      <div className="drawer-control-grid drawer-control-row">
        {actions.map((item) => {
          const itemCopy = copy(item.action);
          return (
            <button
              key={item.action}
              type="button"
              className={itemCopy.className}
              aria-disabled={
                (item.action === "photo" && (recording || recordingAudio || busy)) ||
                busy ||
                pending != null ||
                (item.action === "record" && recordingAudio) ||
                (item.action === "audio" && recording)
                  ? true
                  : undefined
              }
              title={
                item.action === "photo" && (recording || recordingAudio)
                  ? t.errors.photoUnavailable
                  : undefined
              }
              onClick={() => onAction(item.action)}
            >
              <b>{item.icon}</b>
              <span>{itemCopy.label}</span>
              <small>{itemCopy.hint}</small>
            </button>
          );
        })}
      </div>
      <p className={saved ? "drawer-feedback is-ok" : "drawer-feedback"} role="status">
        {saved ? (
          <>
            {saved === "record"
              ? t.console.recordSaved
              : saved === "audio"
                ? t.console.audioSaved
                : t.console.photoSaved}
            {t.console.savedJoin}
            <button type="button" className="drawer-feedback-link" onClick={() => navigate("/files")}>
              {t.console.viewFiles}
            </button>
          </>
        ) : null}
      </p>
      </div>
      {!recording && sessionTof(host, cams, facts?.tof === true).skipped ? (
        <p className="preview-dual-note">{t.deviceMenu.captureTofSkipped}</p>
      ) : null}
      <Notice tone="warn">{error}</Notice>
    </>
  );
}
