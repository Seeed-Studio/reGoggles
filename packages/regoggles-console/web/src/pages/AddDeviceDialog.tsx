import { useState, type FormEvent } from "react";
import { isBoardHost } from "../model/board";
import { useBoardStore } from "../store/useBoardStore";
import { useI18n } from "../i18n/useI18n";

export function AddDeviceDialog({
  open,
  onClose,
  onAdded,
}: {
  open: boolean;
  onClose: () => void;
  onAdded?: () => void;
}) {
  const placeDevice = useBoardStore((state) => state.placeDevice);
  const refreshDevices = useBoardStore((state) => state.refreshDevices);
  const refresh = useBoardStore((state) => state.refresh);
  const { t } = useI18n();
  const [ip, setIp] = useState("");
  const [hint, setHint] = useState<"lan" | "invalid" | "unreachable" | "added">("lan");
  const [connecting, setConnecting] = useState(false);

  if (!open) return null;

  const submit = (event: FormEvent) => {
    event.preventDefault();
    if (connecting) return;
    const host = ip.trim();
    if (!isBoardHost(host)) {
      setHint("invalid");
      return;
    }
    setConnecting(true);
    void placeDevice(host).then((result) => {
      setConnecting(false);
      if (result !== "ok") {
        setHint(result);
        return;
      }
      setHint("added");
      setIp("");
      void refreshDevices().catch(() => undefined);
      void refresh().catch(() => undefined);
      onAdded?.();
      onClose();
    });
  };

  return (
    <div className="add-layer web-add-device-layer" onClick={onClose}>
      <section
        className="add-dialog web-add-device-dialog"
        role="dialog"
        aria-modal="true"
        aria-labelledby="add-device-title"
        onClick={(event) => event.stopPropagation()}
      >
        <header>
          <h2 id="add-device-title">{t.devices.add}</h2>
          <button type="button" className="add-close" onClick={onClose} aria-label={t.devices.close}>
            <svg viewBox="0 0 24 24" aria-hidden="true">
              <path d="M6 6l12 12M18 6 6 18" />
            </svg>
          </button>
        </header>
        <p>{t.devices.addBody}</p>
        <form className="add-form web-ip-connect" onSubmit={submit}>
          <label htmlFor="device-ip">{t.devices.ip}</label>
          <div>
            <input
              id="device-ip"
              value={ip}
              inputMode="decimal"
              autoFocus
              spellCheck={false}
              placeholder={t.devices.ipHint}
              onChange={(event) => {
                setIp(event.target.value);
                setHint("lan");
              }}
            />
            <button className="primary" type="submit" disabled={connecting}>
              {connecting ? t.devices.connecting : t.devices.connect}
            </button>
          </div>
          <small className={hint === "invalid" || hint === "unreachable" ? "warn" : undefined}>
            {hint === "invalid"
              ? t.devices.invalidIp
              : hint === "unreachable"
                ? t.devices.unreachableIp
                : hint === "added"
                  ? t.devices.added
                  : t.devices.sameLan}
          </small>
        </form>
      </section>
    </div>
  );
}
