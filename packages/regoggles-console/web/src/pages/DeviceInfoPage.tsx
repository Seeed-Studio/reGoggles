import { useEffect, useState } from "react";
import { closeBtWindow, downloadSystemReport, isDeviceHostname, listLeds, openBtWindow, readBt, readDeviceName, readHealth, readImu, rebootDevice, setDeviceName, setLed, setModulePower, setPassword, type BtPairingStatus, type DeviceLed, type ImuSample, type SlotFacts } from "../client/device";
import { hostPassword, setHostPassword } from "../client/session";
import { DeviceHttpError } from "../client/http";
import { FACTORY_PASSWORD } from "../store/useDeviceAuthStore";
import { useI18n } from "../i18n/useI18n";
import { formatBytes, linkText, macText } from "../model/format";
import { useBoardStore } from "../store/useBoardStore";
import { pushEventNotice } from "../shell/eventNotice";
import { ConfirmDialog } from "./ConfirmDialog";
import { DeviceSettingFrame, SettingRow, SettingToggle, SheetCard } from "./DeviceSettingFrame";

type Messages = ReturnType<typeof useI18n>["t"];

function slotPowerHint(t: Messages, slot: SlotFacts): string {
  if (slot.status === "absent") return t.status.slotAbsent;
  if (slot.status === "gpio_fault") return t.status.slotFault;
  if (slot.status === "present_off") return t.status.slotPresentOff;
  if (slot.manual) {
    return slot.power ? t.deviceMenu.slotPowerManualOn : t.deviceMenu.slotPowerManualOff;
  }
  return t.status.slotPresentOn;
}

export function DeviceInfoPage() {
  const host = useBoardStore((state) => state.host);
  const devices = useBoardStore((state) => state.devices);
  const facts = useBoardStore((state) => state.facts);
  const link = useBoardStore((state) => state.link);
  const renameDevice = useBoardStore((state) => state.renameDevice);
  const patchFacts = useBoardStore((state) => state.patchFacts);
  const { t } = useI18n();
  const device = devices.find((item) => item.host === host);
  const currentName = device?.name ?? "reGoggles";
  const [name, setName] = useState(currentName);
  const [editing, setEditing] = useState(false);
  const [savingName, setSavingName] = useState(false);
  const [feedback, setFeedback] = useState("");
  const [leds, setLeds] = useState<DeviceLed[]>([]);
  const [confirmReboot, setConfirmReboot] = useState(false);
  const [readingImu, setReadingImu] = useState(false);
  const [imu, setImu] = useState<ImuSample | null>(null);
  const [bt, setBt] = useState<BtPairingStatus | null>(null);
  const [btAt, setBtAt] = useState(0);
  const [now, setNow] = useState(() => Date.now());
  const [openingBt, setOpeningBt] = useState(false);
  const [health, setHealth] = useState<string | null>(null);
  const [slotBusy, setSlotBusy] = useState(false);
  const [oldPassword, setOldPassword] = useState("");
  const [newPassword, setNewPassword] = useState("");
  const [confirmPassword, setConfirmPassword] = useState("");
  const [passwordShown, setPasswordShown] = useState({ old: false, next: false, again: false });
  const [passwordNote, setPasswordNote] = useState<{ text: string; ok: boolean } | null>(null);
  const [passwordBusy, setPasswordBusy] = useState(false);
  const [exportingReport, setExportingReport] = useState(false);
  useEffect(() => {
    setName(currentName);
    setEditing(false);
    setFeedback("");
    setLeds([]);
    setImu(null);
    setBt(null);
    setBtAt(0);
    void readDeviceName(host)
      .then((info) => setName(info.name))
      .catch(() => undefined);
    void listLeds(host).then(setLeds).catch(() => setLeds([]));
    void readBt(host)
      .then((next) => {
        const at = Date.now();
        setBt(next);
        setBtAt(at);
        setNow(at);
      })
      .catch(() => setBt(null));
    setHealth(null);
    setOldPassword(hostPassword(host) || FACTORY_PASSWORD);
    setNewPassword("");
    setConfirmPassword("");
    setPasswordShown({ old: false, next: false, again: false });
    setPasswordNote(null);
    setPasswordBusy(false);
    void readHealth(host).then(setHealth).catch(() => setHealth(null));
    setSlotBusy(false);
  }, [currentName, host]);
  const btLeft =
    bt && bt.open && bt.windowS > 0 && btAt
      ? Math.max(0, bt.remainingS - Math.max(0, Math.floor((now - btAt) / 1000)))
      : 0;
  const btTimed = Boolean(bt?.open && bt.windowS > 0 && btLeft > 0);
  const btAuto = Boolean(bt?.open && bt.auto && !btTimed);
  useEffect(() => {
    if (!bt?.open || bt.windowS <= 0 || !btAt) return;
    const left = Math.max(0, bt.remainingS - Math.floor((Date.now() - btAt) / 1000));
    if (left <= 0) return;
    const tick = window.setInterval(() => setNow(Date.now()), 1000);
    const refresh = window.setTimeout(() => {
      void readBt(host)
        .then((next) => {
          const at = Date.now();
          setBt(next);
          setBtAt(at);
          setNow(at);
        })
        .catch(() => undefined);
    }, (left + 1) * 1000);
    return () => {
      window.clearInterval(tick);
      window.clearTimeout(refresh);
    };
  }, [bt?.open, bt?.windowS, bt?.remainingS, btAt, host]);
  const storage =
    facts?.storageUsed == null || facts.storageTotal == null
      ? t.chrome.unknown
      : `${formatBytes(facts.storageUsed)} / ${formatBytes(facts.storageTotal)}`;
  const slots = facts?.slots ?? [];
  const online = link === "up";
  const shownImu = imu ?? facts?.imuSample;
  const chipUpdates = facts?.chipUpdates ?? [];
  const firmwareProblems = facts?.firmwareProblems ?? [];
  const firmwareLabel = !facts?.firmware
    ? t.chrome.unknown
    : chipUpdates.length > 0
      ? `${facts.firmware} · ${t.status.firmwareUpdate}`
      : facts.firmwareConsistent === true
        ? `${facts.firmware} · ${t.status.firmwareOk}`
        : facts.firmware;

  const trimmedName = name.trim();
  const nameRejected = editing && trimmedName !== "" && !isDeviceHostname(trimmedName);
  const showNameRules = nameRejected || (editing && feedback === t.deviceMenu.nameHint);

  const saveName = (raw = name) => {
    const next = raw.trim();
    if (next && !isDeviceHostname(next)) {
      setFeedback(t.deviceMenu.nameHint);
      return;
    }
    if (!online) {
      setFeedback(t.errors.rejected(""));
      return;
    }
    setSavingName(true);
    setFeedback("");
    void setDeviceName(host, next)
      .then((info) => {
        renameDevice(host, info.name);
        patchFacts({ displayName: info.name });
        setName(info.name);
        setEditing(false);
        setFeedback(t.deviceMenu.nameSaved);
      })
      .catch((error: unknown) => {
        if (error instanceof DeviceHttpError && error.code === "rejected") {
          setFeedback(t.deviceMenu.nameHint);
          return;
        }
        setFeedback(t.errors.rejected(""));
      })
      .finally(() => setSavingName(false));
  };

  return (
    <DeviceSettingFrame title={t.deviceMenu.info}>
      <section className="sheet-hero">
        <img src="/goggles/regoggles_front.png?v=app" alt="" />
        <div>
          <strong>{currentName}</strong>
          <small>
            <i className={online ? "on" : undefined} />
            {online ? t.status.online : t.status.offline}
            {` · ${linkText(facts, host, {
              direct: t.status.directLink,
              ap: t.status.apLink,
              sta: t.status.staLink,
            })}`}
          </small>
        </div>
      </section>
      <SheetCard className="drawer-device-information">
        <div className="device-name-field">
        <div className="sheet-row device-name-row">
          <span>{t.deviceMenu.deviceName}</span>
          {editing ? (
            <div className="device-name-editor">
              <input
                value={name}
                maxLength={63}
                spellCheck={false}
                aria-label={t.deviceMenu.deviceName}
                autoFocus
                disabled={savingName}
                onChange={(event) => {
                  setName(event.target.value);
                  setFeedback("");
                }}
                onKeyDown={(event) => {
                  if (event.key === "Enter") saveName();
                  if (event.key === "Escape") {
                    setName(currentName);
                    setEditing(false);
                    setFeedback("");
                  }
                }}
              />
              <button type="button" aria-label={t.deviceMenu.confirmName} title={t.deviceMenu.confirmName} disabled={savingName} onClick={() => saveName()}>
                <svg viewBox="0 0 24 24" aria-hidden="true">
                  <path d="m4 12 5 5L20 6" />
                </svg>
              </button>
              <button
                type="button"
                aria-label={t.deviceMenu.cancelName}
                title={t.deviceMenu.cancelName}
                onClick={() => {
                  setName(currentName);
                  setEditing(false);
                  setFeedback("");
                }}
              >
                <svg viewBox="0 0 24 24" aria-hidden="true">
                  <path d="M5 5l14 14M19 5 5 19" />
                </svg>
              </button>
            </div>
          ) : (
            <div className="device-name-display">
              <strong>{currentName}</strong>
              <button
                type="button"
                aria-label={t.deviceMenu.editName}
                title={t.deviceMenu.editName}
                disabled={!online}
                onClick={() => {
                  setName(currentName);
                  setEditing(true);
                  setFeedback("");
                }}
              >
                <svg viewBox="0 0 24 24" aria-hidden="true">
                  <path d="m4 20 4.5-1 11-11a2.1 2.1 0 0 0-3-3l-11 11L4 20Z" />
                  <path d="m14.5 6.5 3 3" />
                </svg>
              </button>
            </div>
          )}
        </div>
        </div>
        {editing ? (
          <p className="sheet-hint">
            {showNameRules ? `${t.deviceMenu.nameHint} ` : null}
            <button
              type="button"
              className="sheet-row-action"
              disabled={savingName || !online}
              onClick={() => {
                setName("");
                saveName("");
              }}
            >
              {t.deviceMenu.nameReset}
            </button>
          </p>
        ) : feedback ? (
          <p className={feedback === t.deviceMenu.nameSaved ? "sheet-hint is-ok" : "sheet-hint"}>
            {feedback}
          </p>
        ) : null}
        <SettingRow label={t.deviceMenu.model} value={facts?.model ?? t.chrome.unknown} />
        <SettingRow label={t.status.serial} value={macText(facts, t.chrome.unknown)} copy />
        <SettingRow
          label={t.settings.firmware}
          value={firmwareLabel}
          action={
            <button
              type="button"
              className="sheet-row-action"
              disabled={!online || exportingReport}
              onClick={() => {
                setExportingReport(true);
                void downloadSystemReport(host)
                  .then((blob) => {
                    const url = URL.createObjectURL(blob);
                    const linkEl = document.createElement("a");
                    linkEl.href = url;
                    linkEl.download = `regoggles-${host}-system.txt`;
                    document.body.append(linkEl);
                    linkEl.click();
                    linkEl.remove();
                    window.setTimeout(() => URL.revokeObjectURL(url), 1000);
                  })
                  .catch(() => setFeedback(t.errors.rejected("")))
                  .finally(() => setExportingReport(false));
              }}
            >
              {t.status.exportReport}
            </button>
          }
        />
        {facts?.firmwareBuild ? (
          <SettingRow label={t.status.firmwareBuild} value={facts.firmwareBuild} />
        ) : null}
        {firmwareProblems.length > 0 ? (
          <p className="sheet-hint" title={firmwareProblems.join("\n")}>
            {t.status.firmwareDrift}
          </p>
        ) : null}
        <SettingRow
          label={t.status.link}
          value={linkText(facts, host, {
            direct: t.status.directLink,
            ap: t.status.apLink,
            sta: t.status.staLink,
          })}
        />
        <SettingRow label={t.devices.ip} value={host} copy />
        <SettingRow label={t.settings.storage} value={storage} />
        <SettingRow
          label={t.status.health}
          value={
            health === "warn"
              ? t.status.healthWarn
              : health === "crit"
                ? t.status.healthCrit
                : health === "ok"
                  ? t.status.healthOk
                  : t.chrome.unknown
          }
        />
        <SettingRow
          label={t.status.imu}
          value={
            shownImu
              ? [shownImu.ax, shownImu.ay, shownImu.az]
                  .filter((value): value is number => value != null)
                  .map((value) => value.toFixed(2))
                  .join(", ") || t.chrome.unknown
              : t.chrome.unknown
          }
          action={
            <button
              type="button"
              className="sheet-row-action"
              disabled={readingImu || !online}
              onClick={() => {
                setReadingImu(true);
                void readImu(host)
                  .then(setImu)
                  .catch(() => setFeedback(t.errors.rejected("")))
                  .finally(() => setReadingImu(false));
              }}
            >
              {t.status.imuRead}
            </button>
          }
        />
        <SettingRow
          label={t.status.btPairing}
          value={
            !bt
              ? t.chrome.unknown
              : btTimed
                ? t.status.btWindowOpen(btLeft)
                : btAuto
                  ? t.status.btWindowAuto
                  : t.status.btWindowClosed
          }
          action={
            <button
              type="button"
              className="sheet-row-action"
              disabled={openingBt || !online}
              onClick={() => {
                setOpeningBt(true);
                void (btTimed ? closeBtWindow(host) : openBtWindow(host))
                  .then((next) => {
                    const at = Date.now();
                    setBt(next);
                    setBtAt(at);
                    setNow(at);
                  })
                  .catch(() => setFeedback(t.errors.rejected("")))
                  .finally(() => setOpeningBt(false));
              }}
            >
              {btTimed ? t.status.btCloseWindow : t.status.btOpenWindow}
            </button>
          }
        />
      </SheetCard>
      {leds[0] ? (
        <SheetCard className="device-switches">
          <SettingToggle
            label={t.deviceMenu.led}
            checked={leds[0].on}
            onChange={(next) => {
              void setLed(host, { state: next ? "on" : "off", led: leds[0]!.name })
                .then(() => listLeds(host))
                .then(setLeds)
                .catch(() => setFeedback(t.errors.rejected("")));
            }}
          />
        </SheetCard>
      ) : null}
      {slots.length > 0 ? (
        <SheetCard className="device-switches">
          <p className="sheet-hint">{t.deviceMenu.slotPowerTitle}</p>
          {slots.map((slot) => (
            <SettingToggle
              key={slot.id}
              label={slot.id === 1 ? t.status.slot1 : t.status.slot2}
              hint={slotPowerHint(t, slot)}
              checked={slot.power}
              // An empty slot rejects `on` with 409 (`sys.module.power`), so
              // the switch only appears for a module the coprocessor sees.
              disabled={slotBusy || slot.status === "absent"}
              onChange={(next) => {
                setSlotBusy(true);
                void setModulePower(host, slot.id, next ? "on" : "off")
                  .then((updated) => {
                    patchFacts({ slots: slots.map((item) => (item.id === updated.id ? updated : item)) });
                    setFeedback("");
                  })
                  .catch(() => setFeedback(t.errors.rejected("")))
                  .finally(() => setSlotBusy(false));
              }}
            />
          ))}
        </SheetCard>
      ) : null}
      <SheetCard>
        <form
          className="device-password"
          onSubmit={(event) => {
            event.preventDefault();
            if (passwordBusy) return;
            const reject = (text: string) => setPasswordNote({ text, ok: false });
            if (!oldPassword) {
              reject(t.deviceMenu.passwordNeedCurrent);
              return;
            }
            if (!newPassword) {
              reject(t.deviceMenu.passwordNeedOld);
              return;
            }
            if (newPassword !== confirmPassword) {
              reject(t.deviceMenu.passwordMismatch);
              return;
            }
            if (newPassword.length < 6) {
              reject(t.deviceMenu.passwordShort);
              return;
            }
            if (newPassword === FACTORY_PASSWORD) {
              reject(t.deviceMenu.passwordSameFactory);
              return;
            }
            setPasswordBusy(true);
            setPasswordNote(null);
            void setPassword(host, oldPassword, newPassword)
              .then(() => {
                setHostPassword(host, newPassword);
                setOldPassword(newPassword);
                setNewPassword("");
                setConfirmPassword("");
                setPasswordNote({ text: t.deviceMenu.passwordUpdated, ok: true });
                pushEventNotice(t.deviceMenu.passwordUpdated);
              })
              .catch((error: unknown) => {
                const denied =
                  error instanceof DeviceHttpError &&
                  (error.code === "unauthorized" || error.code === "mustChange");
                const text = denied
                  ? t.deviceMenu.passwordDenied
                  : error instanceof DeviceHttpError && error.code === "unreachable"
                    ? t.login.unreachable
                    : t.errors.rejected("");
                setPasswordNote({ text, ok: false });
              })
              .finally(() => setPasswordBusy(false));
          }}
        >
          <p>{t.deviceMenu.passwordTitle}</p>
          <PasswordField
            label={t.deviceMenu.passwordOld}
            value={oldPassword}
            shown={passwordShown.old}
            autoComplete="current-password"
            showLabel={t.login.showPassword}
            hideLabel={t.login.hidePassword}
            onChange={(value) => {
              setOldPassword(value);
              setPasswordNote(null);
            }}
            onToggle={() => setPasswordShown((current) => ({ ...current, old: !current.old }))}
          />
          <PasswordField
            label={t.deviceMenu.passwordNew}
            value={newPassword}
            shown={passwordShown.next}
            autoComplete="new-password"
            showLabel={t.login.showPassword}
            hideLabel={t.login.hidePassword}
            onChange={(value) => {
              setNewPassword(value);
              setPasswordNote(null);
            }}
            onToggle={() => setPasswordShown((current) => ({ ...current, next: !current.next }))}
          />
          <PasswordField
            label={t.deviceMenu.passwordConfirm}
            value={confirmPassword}
            shown={passwordShown.again}
            autoComplete="new-password"
            showLabel={t.login.showPassword}
            hideLabel={t.login.hidePassword}
            onChange={(value) => {
              setConfirmPassword(value);
              setPasswordNote(null);
            }}
            onToggle={() => setPasswordShown((current) => ({ ...current, again: !current.again }))}
          />
          {passwordNote ? (
            <p className={passwordNote.ok ? "password-note is-ok" : "password-note"} role="alert">
              {passwordNote.text}
            </p>
          ) : null}
          <button type="submit" className="primary" disabled={!online || passwordBusy}>
            {t.deviceMenu.passwordSet}
          </button>
        </form>
      </SheetCard>
      <div className="device-reboot">
        <button type="button" className="danger" onClick={() => setConfirmReboot(true)}>
          {t.deviceMenu.reboot}
        </button>
      </div>
      {confirmReboot ? (
        <ConfirmDialog
          title={t.deviceMenu.rebootAsk}
          body={t.deviceMenu.rebootBody}
          danger
          onCancel={() => setConfirmReboot(false)}
          onAccept={() => {
            setConfirmReboot(false);
            void rebootDevice(host)
              .then(() => setFeedback(t.deviceMenu.rebootSent))
              .catch(() => setFeedback(t.deviceMenu.rebootSent));
          }}
        />
      ) : null}
    </DeviceSettingFrame>
  );
}

function PasswordField({
  label,
  value,
  shown,
  autoComplete,
  showLabel,
  hideLabel,
  onChange,
  onToggle,
}: {
  label: string;
  value: string;
  shown: boolean;
  autoComplete: string;
  showLabel: string;
  hideLabel: string;
  onChange: (value: string) => void;
  onToggle: () => void;
}) {
  return (
    <label>
      <span>{label}</span>
      <span className="device-login-password">
        <input
          type={shown ? "text" : "password"}
          value={value}
          autoComplete={autoComplete}
          onChange={(event) => onChange(event.target.value)}
        />
        <button
          type="button"
          className="device-login-toggle"
          onClick={onToggle}
          aria-label={shown ? hideLabel : showLabel}
        >
          {shown ? (
            <svg viewBox="0 0 24 24" aria-hidden="true">
              <path d="M3 3l18 18" />
              <path d="M10.6 10.6a2 2 0 0 0 2.8 2.8" />
              <path d="M9.9 5.2A10.8 10.8 0 0 1 12 5c5 0 9.3 3.1 11 7.5a12 12 0 0 1-4.2 4.8" />
              <path d="M6.7 6.7A12 12 0 0 0 1 12.5C2.7 16.9 7 20 12 20a10.6 10.8 0 0 0 4.1-.8" />
            </svg>
          ) : (
            <svg viewBox="0 0 24 24" aria-hidden="true">
              <path d="M2 12.5C3.7 8.1 7.9 5 12 5s8.3 3.1 10 7.5c-1.7 4.4-5.9 7.5-10 7.5S3.7 16.9 2 12.5Z" />
              <circle cx="12" cy="12.5" r="3" />
            </svg>
          )}
        </button>
      </span>
    </label>
  );
}