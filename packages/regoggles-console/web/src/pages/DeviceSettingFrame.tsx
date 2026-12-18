import { useState, type ReactNode } from "react";
import { useNavigate } from "react-router-dom";
import { useI18n } from "../i18n/useI18n";
import { pushEventNotice } from "../shell/eventNotice";
import { lastWorkspace } from "../shell/lastWorkspace";
import { PageFrame } from "./PageFrame";

export function DeviceSettingFrame({
  title,
  note,
  back,
  children,
}: {
  title: string;
  note?: string;
  back?: string;
  children: ReactNode;
}) {
  const navigate = useNavigate();
  const { t } = useI18n();
  return (
    <PageFrame chrome={false}>
      <div className="sheet web-device-setting-page" data-drawer-pane="details">
        <header className="sheet-head web-settings-route-head">
          <button type="button" onClick={() => navigate(back ?? lastWorkspace())} aria-label={t.deviceMenu.back}>
            <svg viewBox="0 0 24 24" aria-hidden="true">
              <path d="m14 5-7 7 7 7" />
            </svg>
          </button>
          <h2>{title}</h2>
        </header>
        {note ? <p className="sheet-head-note">{note}</p> : null}
        {children}
      </div>
    </PageFrame>
  );
}

export function SheetCard({
  title,
  className,
  children,
}: {
  title?: string;
  className?: string;
  children: ReactNode;
}) {
  return (
    <section className={className ? `sheet-card ${className}` : "sheet-card"}>
      {title ? <h3>{title}</h3> : null}
      {children}
    </section>
  );
}

export function SettingRow({
  label,
  value,
  copy,
  action,
}: {
  label: string;
  value: string;
  copy?: boolean;
  action?: ReactNode;
}) {
  return (
    <div className="sheet-row">
      <span>{label}</span>
      <span className="sheet-row-value">
        <b>{value}</b>
        {copy ? <CopyButton text={value} /> : null}
        {action}
      </span>
    </div>
  );
}

/** Works on the glasses' plain HTTP page, where the clipboard API is missing. */
function copyText(value: string): boolean {
  const area = document.createElement("textarea");
  area.value = value;
  area.setAttribute("readonly", "");
  area.style.position = "fixed";
  area.style.top = "0";
  area.style.left = "0";
  area.style.opacity = "0";
  document.body.append(area);
  area.focus();
  area.select();
  let ok = false;
  try {
    ok = document.execCommand("copy");
  } catch {
    ok = false;
  }
  area.remove();
  return ok;
}

export function CopyButton({ text }: { text: string }) {
  const { t } = useI18n();
  const [copied, setCopied] = useState(false);
  const value = text.trim();
  if (!value || value === "—" || value === t.chrome.unknown || value === t.status.dash) {
    return null;
  }
  return (
    <button
      type="button"
      className="copy-inline"
      aria-label={copied ? t.chrome.copied : t.chrome.copy}
      title={copied ? t.chrome.copied : t.chrome.copy}
      onClick={() => {
        const done = () => {
          setCopied(true);
          window.setTimeout(() => setCopied(false), 1200);
          pushEventNotice(t.chrome.copied);
        };
        if (copyText(value)) {
          done();
          return;
        }
        const clip = navigator.clipboard;
        if (!clip?.writeText) return;
        void clip.writeText(value).then(done).catch(() => undefined);
      }}
    >
      <svg viewBox="0 0 24 24" aria-hidden="true">
        <rect x="9" y="9" width="11" height="13" rx="2" />
        <path d="M16 9V6a2 2 0 0 0-2-2H6a2 2 0 0 0-2 2v12a2 2 0 0 0 2 2h3" />
      </svg>
    </button>
  );
}

export function SettingToggle({
  label,
  hint,
  checked,
  disabled,
  onChange,
}: {
  label: string;
  hint?: string;
  checked: boolean;
  disabled?: boolean;
  onChange: (next: boolean) => void;
}) {
  return (
    <label className={checked ? "sheet-toggle on" : "sheet-toggle"}>
      <span>
        {label}
        {hint ? <small>{hint}</small> : null}
      </span>
      <input
        type="checkbox"
        checked={checked}
        disabled={disabled}
        onChange={(event) => onChange(event.target.checked)}
      />
      <i />
    </label>
  );
}
