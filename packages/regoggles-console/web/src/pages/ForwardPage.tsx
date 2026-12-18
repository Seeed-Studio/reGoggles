import { rtspUrl } from "../model/board";
import { useI18n } from "../i18n/useI18n";
import { useBoardStore } from "../store/useBoardStore";
import { CopyButton } from "./DeviceSettingFrame";
import { PageFrame } from "./PageFrame";

export function ForwardPage() {
  const { t } = useI18n();
  const host = useBoardStore((state) => state.host);
  const cam0 = rtspUrl(host, 0);
  const cam1 = rtspUrl(host, 1);
  const dual = `${rtspUrl(host, 0, true)}  ${rtspUrl(host, 1, true)}`;

  return (
    <PageFrame title={t.forward.title} note={t.forward.note}>
      <section className="panel">
        <label className="host">
          {t.preview.camera1}
          <span className="sheet-row-value">
            <input readOnly value={cam0} spellCheck={false} />
            <CopyButton text={cam0} />
          </span>
        </label>
        <label className="host">
          {t.preview.camera2}
          <span className="sheet-row-value">
            <input readOnly value={cam1} spellCheck={false} />
            <CopyButton text={cam1} />
          </span>
        </label>
        <label className="host">
          {t.preview.dual}
          <span className="sheet-row-value">
            <input readOnly value={dual} spellCheck={false} />
            <CopyButton text={dual} />
          </span>
        </label>
      </section>
    </PageFrame>
  );
}
