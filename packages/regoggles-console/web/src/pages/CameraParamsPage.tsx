import { useEffect, useState } from "react";
import { useSearchParams } from "react-router-dom";
import { useI18n } from "../i18n/useI18n";
import { useBoardStore } from "../store/useBoardStore";
import {
  applyCameraStreamMains,
  lastDualStart,
  readCameraStatus,
  type CameraLive,
  type DeviceFacts,
} from "../client/device";
import {
  VIDEO_BITRATES,
  VIDEO_RESOLUTIONS,
  applyLiveMains,
  bitrateQuality,
  bitrateFor,
  normalizeBitrate,
  readCameraParams,
  resolutionFor,
  streamMain,
  writeCameraParams,
} from "../store/cameraParams";
import { ConfirmDialog } from "./ConfirmDialog";
import { DeviceSettingFrame, SheetCard } from "./DeviceSettingFrame";
import { Notice } from "./PageFrame";

function OptionPills<T extends string | number>({
  value,
  options,
  disabled,
  onChange,
}: {
  value: T;
  options: { value: T; label: string }[];
  disabled?: boolean;
  onChange: (value: T) => void;
}) {
  return (
    <span className="studio-web-option-pills">
      {options.map((option) => (
        <button
          key={String(option.value)}
          type="button"
          className={option.value === value ? "is-selected" : undefined}
          disabled={disabled}
          aria-pressed={option.value === value}
          onClick={() => onChange(option.value)}
        >
          {option.label}
        </button>
      ))}
    </span>
  );
}

function camera2Available(facts: DeviceFacts | null | undefined): boolean {
  const slot1 = facts?.slots?.find((slot) => slot.id === 1);
  if (slot1) return slot1.status !== "absent";
  return facts?.camera2 === true;
}

function liveText(
  live: CameraLive,
  quality: { high: string; low: string },
): string {
  return [
    live.width != null && live.height != null ? `${live.width}×${live.height}` : null,
    live.fps != null ? `${live.fps} fps` : null,
    live.bitrate != null
      ? bitrateQuality(live.bitrate) === "high"
        ? quality.high
        : quality.low
      : null,
    live.codec,
  ]
    .filter((bit): bit is string => Boolean(bit))
    .join(" · ");
}

export function CameraParamsPage() {
  const host = useBoardStore((state) => state.host);
  const { t } = useI18n();
  const [params] = useSearchParams();
  const dual = params.get("cams") === "0,1" || params.get("dual") === "1";
  const cam = dual ? 0 : params.get("cam") === "1" ? 1 : 0;
  const [choice, setChoice] = useState(() => readCameraParams(host));
  const [saved, setSaved] = useState<"saved" | "applied" | "">("");
  const [busy, setBusy] = useState(false);
  const [confirm, setConfirm] = useState(false);
  const [liveLabel, setLiveLabel] = useState("");
  const [editedCam, setEditedCam] = useState<0 | 1 | null>(null);
  const quality = { high: t.preview.qualityHigh, low: t.preview.qualityLow };
  const facts = useBoardStore((state) => state.facts);
  const showCamera2 = camera2Available(facts);
  const cams = showCamera2 ? [0, 1] : [0];
  useEffect(() => {
    const local = readCameraParams(host);
    setChoice(local);
    setSaved("");
    setEditedCam(null);
    setLiveLabel("");
    let cancelled = false;
    void (async () => {
      try {
        const live = await readCameraStatus(host, cam);
        if (cancelled) return;
        setLiveLabel(liveText(live, quality));
        const next = applyLiveMains(local, live, lastDualStart(host));
        setChoice(next);
        writeCameraParams(host, next);
      } catch {
        if (!cancelled) setLiveLabel("");
      }
    })();
    return () => {
      cancelled = true;
    };
  }, [host, cam, dual, quality.high, quality.low]);

  const setResolution = (target: number, value: string) => {
    setEditedCam(target === 1 ? 1 : 0);
    setChoice(
      target === 1
        ? { ...choice, videoRes1: value, saved: false }
        : { ...choice, videoRes: value, saved: false },
    );
    setSaved("");
  };

  const setBitrate = (target: number, value: number) => {
    const rate = normalizeBitrate(value);
    setEditedCam(target === 1 ? 1 : 0);
    setChoice(
      target === 1
        ? { ...choice, videoBitrate1: rate, saved: false }
        : { ...choice, videoBitrate: rate, saved: false },
    );
    setSaved("");
  };

  const apply = () => {
    setConfirm(false);
    setBusy(true);
    const next = { ...choice, saved: true };
    writeCameraParams(host, next);
    setChoice(next);
    if (useBoardStore.getState().facts?.recording === true) {
      setSaved("saved");
      setBusy(false);
      return;
    }
    void (async () => {
      try {
        const result = await applyCameraStreamMains(
          host,
          {
            0: streamMain(next, 0),
            1: streamMain(next, 1),
          },
          editedCam ?? cam,
        );
        setLiveLabel(liveText(result.live, quality));
        if (result.applied) {
          const synced = applyLiveMains(next, result.live, lastDualStart(host));
          setChoice(synced);
          writeCameraParams(host, synced);
        }
        setSaved(result.applied ? "applied" : "saved");
      } catch {
        setSaved("saved");
      } finally {
        setBusy(false);
      }
    })();
  };

  const camBlock = (target: number) => (
    <SheetCard
      key={target}
      title={target === 1 ? t.status.camera2 : t.status.camera1}
      className="studio-web-camera-list"
    >
      <div className="camera-form">
        <div className="web-device-select-row">
          <span>{t.deviceMenu.videoRes}</span>
          <OptionPills
            value={resolutionFor(choice, target)}
            options={VIDEO_RESOLUTIONS.map((item) => ({ value: item.label, label: item.label }))}
            onChange={(value) => setResolution(target, value)}
          />
        </div>
        <div className="web-device-select-row">
          <span>{t.deviceMenu.videoBitrate}</span>
          <OptionPills
            value={bitrateFor(choice, target)}
            options={VIDEO_BITRATES.map((bps) => ({
              value: bps,
              label: bps === 4_000_000 ? t.deviceMenu.bitrateHigh : t.deviceMenu.bitrateLow,
            }))}
            onChange={(value) => setBitrate(target, value)}
          />
        </div>
      </div>
    </SheetCard>
  );

  return (
    <DeviceSettingFrame
      title={t.deviceMenu.camera}
      note={showCamera2 ? t.deviceMenu.dualParams : undefined}
    >
      {liveLabel ? <Notice>{`${t.status.cameraLive}: ${liveLabel}`}</Notice> : null}
      <form
        id="camera-params"
        onSubmit={(event) => {
          event.preventDefault();
          setConfirm(true);
        }}
      >
        {cams.map((target) => camBlock(target))}
        <SheetCard className="studio-web-camera-list">
          <div className="camera-form">
            <div className="web-device-select-row">
              <span>{t.deviceMenu.videoCodec}</span>
              <OptionPills value="H.264" options={[{ value: "H.264", label: "H.264" }]} disabled onChange={() => undefined} />
            </div>
            <div className="web-device-select-row">
              <span>{t.deviceMenu.frameRate}</span>
              <OptionPills value="30 fps" options={[{ value: "30 fps", label: "30 fps" }]} disabled onChange={() => undefined} />
            </div>
          </div>
        </SheetCard>
      </form>
      <div className="sheet-actions">
        <button className="primary" type="submit" form="camera-params" disabled={busy}>
          {t.deviceMenu.saveSettings}
        </button>
      </div>
      <Notice>
        {saved === "applied"
          ? t.deviceMenu.settingsApplied
          : saved === "saved"
            ? t.deviceMenu.settingsSaved
            : null}
      </Notice>
      {confirm ? (
        <ConfirmDialog
          title={t.deviceMenu.cameraApplyTitle}
          body={t.deviceMenu.cameraApplyBody}
          onCancel={() => setConfirm(false)}
          onAccept={apply}
        />
      ) : null}
    </DeviceSettingFrame>
  );
}