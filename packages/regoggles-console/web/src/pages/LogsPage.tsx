import { useEffect, useMemo, useState } from "react";
import { downloadLogBundle, downloadSystemReport, listLogs, tailLog, type DeviceLogFile } from "../client/device";
import { useI18n } from "../i18n/useI18n";
import { linkKindOf } from "../model/board";
import { useBoardStore } from "../store/useBoardStore";
import { DeviceSettingFrame } from "./DeviceSettingFrame";
import { Notice } from "./PageFrame";
import { useNotice } from "./useNotice";

type LogLevel = "ALL" | "INFO" | "WARN" | "ERROR";

function lineLevel(line: string): LogLevel {
  if (/\bERROR\b/i.test(line)) return "ERROR";
  if (/\bWARN(ING)?\b/i.test(line)) return "WARN";
  if (/\bINFO\b/i.test(line)) return "INFO";
  return "INFO";
}

export function LogsPage() {
  const { t } = useI18n();
  const { notice, tone, run } = useNotice();
  const host = useBoardStore((state) => state.host);
  const devices = useBoardStore((state) => state.devices);
  const link = useBoardStore((state) => state.link);
  const [files, setFiles] = useState<DeviceLogFile[]>([]);
  const [source, setSource] = useState("");
  const [body, setBody] = useState<string | null>(null);
  const [level, setLevel] = useState<LogLevel>("ALL");
  const [query, setQuery] = useState("");
  const [busy, setBusy] = useState(false);
  const device = devices.find((item) => item.host === host);
  const name = device?.name ?? "reGoggles";
  const linkLabel = linkKindOf(host) === "direct" ? t.status.directLink : t.status.lanLink;
  const lines = useMemo(
    () => (body ? body.split(/\r?\n/).filter((line) => line.length > 0) : []),
    [body],
  );
  const visible = lines.filter((line) => {
    if (level !== "ALL" && lineLevel(line) !== level) return false;
    if (!query.trim()) return true;
    return line.toLowerCase().includes(query.trim().toLowerCase());
  });

  const load = (name = source) => {
    void run(async () => {
      setBusy(true);
      try {
        const listed = await listLogs(host);
        setFiles(listed);
        const next =
          name && listed.some((item) => item.name === name)
            ? name
            : listed[0]?.name ?? "";
        setSource(next);
        if (!next) {
          setBody(null);
          return;
        }
        const tail = await tailLog(host, next);
        setBody(tail.join("\n"));
      } finally {
        setBusy(false);
      }
    });
  };

  useEffect(() => {
    load("");
    // Host change should fetch from scratch, not keep the previous file name.
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [host]);

  const saveBlob = (blob: Blob, filename: string) => {
    const url = URL.createObjectURL(blob);
    const linkEl = document.createElement("a");
    linkEl.href = url;
    linkEl.download = filename;
    document.body.append(linkEl);
    linkEl.click();
    linkEl.remove();
    window.setTimeout(() => URL.revokeObjectURL(url), 1000);
  };

  const download = () => {
    void run(async () => {
      const blob = await downloadLogBundle(host);
      saveBlob(blob, `regoggles-${host}-logs.zip`);
    });
  };

  const downloadReport = () => {
    void run(async () => {
      const blob = await downloadSystemReport(host);
      saveBlob(blob, `regoggles-${host}-system.txt`);
    });
  };

  return (
    <DeviceSettingFrame title={t.logs.title} note={t.logs.note}>
      <div className="log-panel">
        <div className="log-toolbar">
          <div className="segment" role="tablist" aria-label={t.logs.all}>
            {(["ALL", "INFO", "WARN", "ERROR"] as const).map((value) => (
              <button
                key={value}
                type="button"
                className={level === value ? "on" : undefined}
                onClick={() => setLevel(value)}
              >
                {value === "ALL"
                  ? t.logs.all
                  : value === "INFO"
                    ? t.logs.info
                    : value === "WARN"
                      ? t.logs.warn
                      : t.logs.error}
              </button>
            ))}
          </div>
          <input
            className="log-search"
            value={query}
            onChange={(event) => setQuery(event.target.value)}
            placeholder={t.logs.search}
            aria-label={t.logs.search}
          />
          <div className="log-toolbar-actions">
            <button type="button" onClick={() => load()} disabled={busy}>
              {t.logs.refresh}
            </button>
            <button type="button" onClick={download} disabled={busy}>
              {t.logs.bundle}
            </button>
            <button type="button" onClick={downloadReport} disabled={busy}>
              {t.logs.report}
            </button>
          </div>
        </div>
        {files.length > 1 ? (
          <div className="log-sources" aria-label={t.logs.source}>
            <span>{t.logs.source}</span>
            {files.map((file) => (
              <button
                key={file.name}
                type="button"
                className={source === file.name ? "on" : undefined}
                onClick={() => load(file.name)}
              >
                {file.name}
              </button>
            ))}
          </div>
        ) : null}
        <div className="log-shell">
          <div className="log-bar">
            <span>
              {name}
              {source ? ` · ${source}` : ""}
            </span>
            <span>
              <em className={link === "up" && body ? "on" : undefined}>
                <i />
                {body ? t.logs.live : t.logs.idle}
              </em>
              {`  ${linkLabel} · ${host}`}
            </span>
          </div>
          <div className="log-output" aria-live="polite">
            {visible.length > 0 ? (
              visible.map((line, index) => (
                <p
                  key={`${index}-${line.slice(0, 24)}`}
                  data-level={lineLevel(line)}
                >
                  {line}
                </p>
              ))
            ) : (
              <div className="log-empty">
                {busy ? t.logs.reading : t.logs.emptyHint}
              </div>
            )}
          </div>
        </div>
      </div>
      <Notice tone={tone}>{notice}</Notice>
    </DeviceSettingFrame>
  );
}
