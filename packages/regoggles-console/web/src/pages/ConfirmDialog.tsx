import { useI18n } from "../i18n/useI18n";

export function ConfirmDialog({
  title,
  body,
  danger,
  confirmLabel,
  cancelLabel,
  onAccept,
  onCancel,
}: {
  title: string;
  body: string;
  danger?: boolean;
  confirmLabel?: string;
  cancelLabel?: string;
  onAccept: () => void;
  onCancel: () => void;
}) {
  const { t } = useI18n();
  return (
    <div className="add-layer web-confirm-layer" onClick={onCancel}>
      <section
        className="add-dialog web-confirm-dialog"
        role="dialog"
        aria-modal="true"
        aria-labelledby="confirm-title"
        onClick={(event) => event.stopPropagation()}
      >
        <h2 id="confirm-title">{title}</h2>
        <p>{body}</p>
        <div className="confirm-actions">
          <button type="button" onClick={onCancel}>
            {cancelLabel ?? t.settings.cancel}
          </button>
          <button type="button" className={danger ? "danger web-confirm-danger" : "primary"} onClick={onAccept}>
            {confirmLabel ?? t.settings.confirm}
          </button>
        </div>
      </section>
    </div>
  );
}
