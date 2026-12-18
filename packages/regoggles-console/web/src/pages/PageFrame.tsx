import { useEffect, type ReactNode } from "react";
import { useI18n } from "../i18n/useI18n";
import { useBoardStore } from "../store/useBoardStore";

export function PageFrame({
  title,
  note,
  children,
  chrome = true,
}: {
  title?: string;
  note?: string;
  children: ReactNode;
  chrome?: boolean;
}) {
  const host = useBoardStore((state) => state.host);
  const refresh = useBoardStore((state) => state.refresh);
  const { t } = useI18n();
  useEffect(() => {
    void refresh().catch(() => undefined);
  }, [host, refresh]);
  return (
    <section className="page">
      {chrome && title ? (
        <header className="page-head">
          <h1>{title}</h1>
          <div className="statusbar">
            <span className="chip">
              {t.chrome.glasses} <strong>{host}</strong>
            </span>
          </div>
        </header>
      ) : null}
      <div className={chrome ? "page-body" : "page-body flush"}>
        {note ? <p className="lede">{note}</p> : null}
        {children}
      </div>
    </section>
  );
}

export function Notice({
  children,
  tone = "info",
  onClose,
}: {
  children: string | null;
  tone?: "info" | "warn";
  onClose?: () => void;
}) {
  if (!children) return null;
  return (
    <p className={tone === "warn" ? "notice warn" : "notice"}>
      <span>{children}</span>
      {onClose ? (
        <button type="button" className="notice-close" aria-label="close" onClick={onClose}>
          ×
        </button>
      ) : null}
    </p>
  );
}
