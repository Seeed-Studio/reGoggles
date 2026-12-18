import { useState } from "react";
import { factoryResetDevice, forgetDevice } from "../client/device";
import { useI18n } from "../i18n/useI18n";
import { formatBytes } from "../model/format";
import { useBoardStore } from "../store/useBoardStore";
import { Notice, PageFrame } from "./PageFrame";
import { useNotice } from "./useNotice";

export function SettingsPage() {
  const host = useBoardStore((state) => state.host);
  const facts = useBoardStore((state) => state.facts);
  const refresh = useBoardStore((state) => state.refresh);
  const clearFacts = useBoardStore((state) => state.clearFacts);
  const { t } = useI18n();
  const { notice, tone, run } = useNotice();
  const [confirming, setConfirming] = useState<"unpair" | "factory" | null>(null);

  return (
    <PageFrame title={t.settings.title} note={t.settings.note}>
      <section className="panel flat">
        <div className="panel-head">
          <span>{t.nav.settings}</span>
          <button type="button" className="quiet" onClick={() => void run(() => refresh())}>
            {t.settings.read}
          </button>
        </div>
        <dl className="facts">
          <div>
            <dt>{t.settings.storage}</dt>
            <dd>
              {facts?.storageUsed == null || facts.storageTotal == null
                ? t.chrome.unknown
                : `${formatBytes(facts.storageUsed)} / ${formatBytes(facts.storageTotal)}`}
            </dd>
          </div>
          <div>
            <dt>{t.settings.firmware}</dt>
            <dd>
              {facts?.firmware ?? t.chrome.unknown}
              {facts?.chipUpdates?.length
                ? ` · ${t.status.firmwareUpdate}`
                : facts?.firmwareConsistent === true
                  ? ` · ${t.status.firmwareOk}`
                  : ""}
            </dd>
          </div>
        </dl>
      </section>

      <div className="foot">
        <div className="row">
          <button type="button" onClick={() => setConfirming("unpair")}>
            {t.settings.unpair}
          </button>
          <button type="button" className="danger" onClick={() => setConfirming("factory")}>
            {t.settings.factory}
          </button>
        </div>
        {confirming ? (
          <div className="confirm">
            <p>{confirming === "factory" ? t.settings.factoryConfirm : t.settings.unpairConfirm}</p>
            <div className="row">
              <button
                type="button"
                className={confirming === "factory" ? "danger" : "primary"}
                onClick={() => {
                  const factory = confirming === "factory";
                  setConfirming(null);
                  void run(async () => {
                    const result = factory
                      ? await factoryResetDevice(host)
                      : await forgetDevice(host, false);
                    clearFacts();
                    return result === "sent"
                      ? factory
                        ? t.settings.sent
                        : t.settings.forgotten
                      : t.settings.localOnly;
                  });
                }}
              >
                {t.settings.confirm}
              </button>
              <button type="button" onClick={() => setConfirming(null)}>
                {t.settings.cancel}
              </button>
            </div>
          </div>
        ) : null}
      </div>
      <Notice tone={tone}>{notice}</Notice>
    </PageFrame>
  );
}
