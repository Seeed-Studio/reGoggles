import { formatBytes, percentLabel, rssiBars, storageShare } from "../model/format";
import { linkKindOf } from "../model/board";
import { useNavigate } from "react-router-dom";
import { readCaptureChoice } from "../client/captureChoice";
import { useBoardStore } from "../store/useBoardStore";
import { useI18n } from "../i18n/useI18n";
import { CopyButton } from "./DeviceSettingFrame";
import { GogglesStage } from "./GogglesStage";
import { PageFrame } from "./PageFrame";

function StatusChip({
  label,
  on,
  href,
}: {
  label: string;
  on: boolean;
  href?: string | null;
}) {
  const navigate = useNavigate();
  const className = on ? undefined : "is-off";
  if (!href) {
    return <b className={className}>{label}</b>;
  }
  return (
    <button type="button" className={className} onClick={() => navigate(href)}>
      {label}
      <svg viewBox="0 0 24 24" aria-hidden="true">
        <path d="m9 6 6 6-6 6" />
      </svg>
    </button>
  );
}

export function StatusPage() {
  const host = useBoardStore((state) => state.host);
  const facts = useBoardStore((state) => state.facts);
  const link = useBoardStore((state) => state.link);
  const { t } = useI18n();
  const navigate = useNavigate();
  const online = link === "up";
  const share = storageShare(facts?.storageUsed ?? null, facts?.storageTotal ?? null);
  const storageLabel =
    facts?.storageUsed == null || facts.storageTotal == null
      ? t.chrome.unknown
      : `${formatBytes(facts.storageUsed)} / ${formatBytes(facts.storageTotal)}`;
  const statusText =
    link === "up" ? t.status.online : link === "down" ? t.status.offline : t.status.idle;
  const bars = rssiBars(facts?.rssi ?? null);
  const linkIp = facts?.wifiIp || host;
  const linkMode =
    facts?.wifiMode === "ap"
      ? { name: t.status.apLink, kind: t.status.apLink }
      : facts?.wifiMode === "sta"
        ? { name: t.status.staLink, kind: t.status.staLink }
        : linkKindOf(host) === "direct"
          ? { name: t.status.usbRndis, kind: t.status.usbKind }
          : { name: t.status.lanLink, kind: t.status.lanLink };
  const linkLabel = link === "up" ? linkMode.name : statusText;
  const linkCaption = link === "up" ? `${linkIp} · ${linkMode.kind}` : linkIp;
  const addonsKnown = facts?.tof != null || facts?.io != null;
  const showTof = addonsKnown && (facts?.tof === true || readCaptureChoice(host).tof);
  const showIo = facts?.io === true;

  const ring = (share: number | null) => {
    const pct = share == null ? 0 : Math.max(0, Math.min(100, share));
    return {
      background: `radial-gradient(circle closest-side, var(--studio-white) 72%, transparent 74%), conic-gradient(var(--studio-accent) ${pct}%, var(--studio-track) 0)`,
    };
  };

  const chipUpdates = facts?.chipUpdates ?? [];
  const updateNames = chipUpdates.map((chip) => t.status.chipName[chip.target]);

  return (
    <PageFrame chrome={false}>
      {chipUpdates.length > 0 ? (
        <button type="button" className="web-status-update" onClick={() => navigate("/upgrade")}>
          <i aria-hidden="true">
            <svg viewBox="0 0 24 24">
              <path d="M12 19V5M6 11l6-6 6 6" />
            </svg>
          </i>
          <span>
            <strong>{t.status.updateBanner(updateNames)}</strong>
            <small>
              {chipUpdates.length === 1
                ? t.status.updateBannerOne(chipUpdates[0].current, chipUpdates[0].bundled)
                : t.status.updateBannerMany}
            </small>
          </span>
          <em>
            {t.status.goUpgrade}
            <svg viewBox="0 0 24 24" aria-hidden="true">
              <path d="m9 6 6 6-6 6" />
            </svg>
          </em>
        </button>
      ) : null}
      <section className="web-status-overview" aria-label={t.workspace.status}>
        <div className="web-status-visual">
          <GogglesStage />
          <span className={online ? "web-status-online" : "web-status-online off"}>
            <i />
            {statusText}
          </span>
          <img src="/goggles/regoggles-oblique.png" alt="" />
        </div>
        <div className="web-status-metrics">
          <div className="studio-web-metric-card">
            <span className="studio-web-metric-label">{t.status.emmc}</span>
            <div className="studio-web-metric-reading">
              <span className="studio-web-metric-value">{percentLabel(share)}</span>
              <span className="studio-web-ring" style={ring(share)} aria-hidden="true" />
            </div>
            <span className="studio-web-metric-caption">{storageLabel}</span>
          </div>
          <div className="studio-web-metric-card">
            <span className="studio-web-metric-label">{t.status.temp}</span>
            <div className="studio-web-metric-reading">
              <span className="studio-web-metric-value">
                {facts?.deviceTemp == null ? t.status.dash : `${Math.round(facts.deviceTemp)}°`}
              </span>
              <svg className="studio-web-thermo-svg" viewBox="0 0 24 24" aria-hidden="true">
                <path
                  className="thermo-track"
                  d="M12 2.5A3 3 0 0 0 9 5.5v7.65a5.25 5.25 0 1 0 6 0V5.5a3 3 0 0 0-3-3Z"
                />
                <rect className="thermo-fill" x="10.4" y="8.2" width="3.2" height="8" rx="1.6" />
                <circle className="thermo-fill" cx="12" cy="17.3" r="3.4" />
              </svg>
            </div>
            <span className="studio-web-metric-caption">
              {facts?.deviceTemp == null ? t.status.tempUnknown : t.status.healthOk}
            </span>
          </div>
          <div className="studio-web-metric-card">
            <span className="studio-web-metric-label">{t.status.link}</span>
            <div className="studio-web-metric-reading">
              <span className="studio-web-metric-value is-text">{linkLabel}</span>
              <span className="studio-web-signal-bars" aria-hidden="true">
                {[1, 2, 3, 4].map((level) => (
                  <b key={level} style={{ opacity: level <= bars ? 1 : 0.28 }} />
                ))}
              </span>
            </div>
            <span className="studio-web-metric-caption">
              {linkCaption}
              <CopyButton text={linkIp} />
            </span>
          </div>
        </div>
        <div className="web-status-modules">
          <span>{t.status.modules}</span>
          {facts?.camera1 === true ? (
            <StatusChip label={t.status.camera1} on href="/device/camera?cam=0" />
          ) : null}
          {facts?.camera2 === true ? (
            <StatusChip label={t.status.camera2} on href="/device/camera?cam=1" />
          ) : null}
          {facts?.imu === true ? <StatusChip label={t.status.imu} on /> : null}
          {showTof ? (
            <StatusChip label={t.modules.tof} on={facts?.tof === true} href="/device/modules/tof" />
          ) : null}
          {showIo ? <StatusChip label={t.modules.io} on href="/device/modules/io" /> : null}
          {facts?.healthLevel && facts.healthLevel !== "ok" ? (
            <b className="is-off">
              {facts.healthLevel === "crit" ? t.status.healthCrit : t.status.healthWarn}
            </b>
          ) : null}
        </div>
      </section>
    </PageFrame>
  );
}
