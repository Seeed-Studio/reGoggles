import { useEffect, useState } from "react";
import { readCaptureChoice, writeCaptureChoice, type CaptureChoice } from "../client/captureChoice";
import { useI18n } from "../i18n/useI18n";
import { useBoardStore } from "../store/useBoardStore";
import { DeviceSettingFrame, SheetCard } from "./DeviceSettingFrame";
import { Notice } from "./PageFrame";

function ToggleRow({
  label,
  hint,
  on,
  onToggle,
}: {
  label: string;
  hint?: string;
  on: boolean;
  onToggle: () => void;
}) {
  return (
    <button type="button" className={on ? "sheet-toggle on" : "sheet-toggle"} onClick={onToggle}>
      <span>
        <strong>{label}</strong>
        {hint ? <small>{hint}</small> : null}
      </span>
      <i />
    </button>
  );
}

export function CaptureTypesPage() {
  const host = useBoardStore((state) => state.host);
  const facts = useBoardStore((state) => state.facts);
  const { t } = useI18n();
  const [choice, setChoice] = useState(() => readCaptureChoice(host));
  const [saved, setSaved] = useState(false);
  useEffect(() => {
    setChoice(readCaptureChoice(host));
    setSaved(false);
  }, [host]);

  const flip = (key: keyof CaptureChoice) => {
    setChoice({ ...choice, [key]: !choice[key] });
    setSaved(false);
  };

  const rows = [
    facts?.camera1 === true
      ? { key: "camera1" as const, label: t.status.camera1, hint: t.deviceMenu.captureCamera1Hint }
      : null,
    facts?.camera2 === true
      ? { key: "camera2" as const, label: t.status.camera2, hint: t.deviceMenu.captureCamera2Hint }
      : null,
    facts?.tof === true
      ? { key: "tof" as const, label: t.modules.tof, hint: t.deviceMenu.captureTofHint }
      : null,
    facts?.imu === true || facts?.imu1 === true
      ? { key: "imu" as const, label: t.status.imu, hint: t.deviceMenu.captureImuHint }
      : null,
  ].filter((row) => row != null);

  return (
    <DeviceSettingFrame title={t.deviceMenu.capture} note={t.deviceMenu.captureNote}>
      {rows.length > 0 ? (
        <SheetCard className="web-capture-dropdown">
          {rows.map((row) => (
            <ToggleRow
              key={row.key}
              label={row.label}
              hint={row.hint}
              on={choice[row.key]}
              onToggle={() => flip(row.key)}
            />
          ))}
        </SheetCard>
      ) : (
        <p className="sheet-head-note">
          {facts ? t.deviceMenu.captureNothing : t.modules.checking}
        </p>
      )}
      <div className="sheet-actions">
        <button
          type="button"
          className="primary"
          disabled={rows.length === 0}
          onClick={() => {
            writeCaptureChoice(host, choice);
            setSaved(true);
          }}
        >
          {t.deviceMenu.saveSettings}
        </button>
      </div>
      <Notice>{saved ? t.deviceMenu.captureSaved : null}</Notice>
    </DeviceSettingFrame>
  );
}
