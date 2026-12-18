import { useEffect, useRef, useState } from "react";
import { useNavigate } from "react-router-dom";
import {
  DeviceProtocolError,
  readCameraStatus,
  readModuleStatus,
  readTofFrame,
  readTofStatus,
  setTofFlip,
  slotUsable,
  startTof,
  stopTof,
  type TofDepth,
  type TofLive,
} from "../client/device";
import { DeviceHttpError } from "../client/http";
import { useI18n } from "../i18n/useI18n";
import type { Messages } from "../i18n/zh";
import { useBoardStore } from "../store/useBoardStore";
import { DeviceSettingFrame, SettingRow, SheetCard } from "./DeviceSettingFrame";
import { Notice } from "./PageFrame";

export function ModulesPage() {
  const navigate = useNavigate();
  const { t } = useI18n();
  const facts = useBoardStore((state) => state.facts);
  const copy = t.modules;
  const known = facts?.tof != null || facts?.io != null;
  const slot2 = facts?.slots?.find((slot) => slot.id === 2);
  const unknown =
    known && slotUsable(slot2) && facts?.tof === false && facts?.io === false;
  return (
    <DeviceSettingFrame title={copy.title} note={copy.note}>
      <SheetCard>
        <ModuleLink
          title={copy.tof}
          hint={copy.tofHint}
          state={moduleState(known, facts?.tof === true)}
          onOpen={() => navigate("/device/modules/tof")}
        />
        <ModuleLink
          title={copy.io}
          hint={copy.ioHint}
          state={moduleState(known, facts?.io === true)}
          onOpen={() => navigate("/device/modules/io")}
        />
      </SheetCard>
      {unknown ? <p className="module-note">{copy.unknown}</p> : null}
    </DeviceSettingFrame>
  );
}

function moduleState(known: boolean, present: boolean): "ready" | "missing" | "checking" {
  if (!known) return "checking";
  if (!present) return "missing";
  return "ready";
}

function ModuleLink({
  title,
  hint,
  state,
  onOpen,
}: {
  title: string;
  hint: string;
  state: "ready" | "missing" | "checking";
  onOpen: () => void;
}) {
  const { t } = useI18n();
  const status =
    state === "ready" ? t.modules.seated : state === "missing" ? t.modules.missing : t.modules.checking;
  return (
    <button
      type="button"
      className={`module-link is-${state}`}
      disabled={state !== "ready"}
      onClick={onOpen}
    >
      <i aria-hidden="true" />
      <span>
        <strong>{title}</strong>
        <small>{hint}</small>
      </span>
      <em>{status}</em>
      {state === "ready" ? (
        <svg viewBox="0 0 24 24" aria-hidden="true">
          <path d="m9 6 6 6-6 6" />
        </svg>
      ) : (
        <svg viewBox="0 0 24 24" aria-hidden="true" />
      )}
    </button>
  );
}

export function IoPage() {
  const host = useBoardStore((state) => state.host);
  const { t } = useI18n();
  const copy = t.modules;
  const [info, setInfo] = useState<Record<string, unknown> | null>(null);
  const [loaded, setLoaded] = useState(false);

  useEffect(() => {
    let alive = true;
    void readModuleStatus(host)
      .then((row) => {
        if (alive) setInfo(row);
      })
      .catch(() => {
        if (alive) setInfo(null);
      })
      .finally(() => {
        if (alive) setLoaded(true);
      });
    return () => {
      alive = false;
    };
  }, [host]);

  const present = info?.present === true || info?.present === 1 || info?.present === "1";
  const show = (value: unknown) => {
    const text = value == null ? "" : `${value}`.trim();
    return text || copy.dash;
  };
  const missing = loaded && info != null && !present;
  return (
    <DeviceSettingFrame title={copy.io} note={copy.ioBody} back="/device/modules">
      {missing ? (
        <Notice>{copy.ioAbsent}</Notice>
      ) : (
        <SheetCard>
          <SettingRow label={copy.ioVersion} value={show(info?.version)} />
          <SettingRow label={copy.ioBuild} value={show(info?.build_id)} />
          <SettingRow label={copy.ioSlot} value={show(info?.active_slot)} />
          <SettingRow label={copy.ioLink} value={show(info?.link)} />
        </SheetCard>
      )}
    </DeviceSettingFrame>
  );
}

export function TofPage() {
  const host = useBoardStore((state) => state.host);
  const { t } = useI18n();
  const copy = t.modules;
  const canvasRef = useRef<HTMLCanvasElement>(null);
  const [status, setStatus] = useState<TofLive | null>(null);
  const [frame, setFrame] = useState<TofDepth | null>(null);
  const [hz, setHz] = useState(30);
  const [hflip, setHflip] = useState(false);
  const [vflip, setVflip] = useState(false);
  const [camera2, setCamera2] = useState(false);
  const [busy, setBusy] = useState(false);
  const [notice, setNotice] = useState<string | null>(null);
  const streamingRef = useRef(false);
  const hzRef = useRef(30);
  const hzReady = useRef(false);
  streamingRef.current = status?.streaming === true;
  hzRef.current = hz;

  useEffect(() => {
    const canvas = canvasRef.current;
    if (!canvas) return;
    paintDepth(canvas, frame, status?.minX ?? null, status?.minY ?? null);
  }, [frame, status?.minX, status?.minY]);

  useEffect(() => {
    let alive = true;
    let framing = false;
    let ticks = 0;
    const load = async (announce: boolean) => {
      try {
        const live = await readTofStatus(host);
        if (!alive) return;
        setStatus(live);
        if (live) {
          setHflip(live.hflip);
          setVflip(live.vflip);
          if (!hzReady.current) {
            setHz(snapHz(live.hz));
            hzReady.current = true;
          }
          if (announce && !live.present) setNotice(copy.absent);
        } else if (announce) {
          setNotice(copy.absent);
        }
        const camera = await readCameraStatus(host).catch(() => null);
        if (alive && camera) setCamera2(camera.activeCams.includes(1));
      } catch (error) {
        if (announce && alive) setNotice(tofNotice(error, copy));
      }
    };
    void load(true);
    const timer = window.setInterval(() => {
      ticks += 1;
      if (ticks % 10 === 0) void load(false);
      if (!streamingRef.current || framing) return;
      framing = true;
      void readTofFrame(host)
        .then((next) => {
          if (alive && next) setFrame(next);
        })
        .catch(() => undefined)
        .finally(() => {
          framing = false;
        });
    }, 200);
    return () => {
      alive = false;
      window.clearInterval(timer);
    };
  }, [host, copy]);

  const present = status?.present === true;
  const streaming = status?.streaming === true;

  const begin = async (rate: number) => {
    setBusy(true);
    try {
      const camera = await readCameraStatus(host);
      if (camera.activeCams.includes(1)) {
        setCamera2(true);
        setNotice(copy.busy);
        return;
      }
      const live = await startTof(host, rate);
      setStatus(live);
      setNotice(live && !live.present ? copy.absent : null);
    } catch (error) {
      const live = await readTofStatus(host).catch(() => null);
      if (live?.streaming) {
        setStatus(live);
        setNotice(null);
        return;
      }
      setNotice(tofNotice(error, copy));
    } finally {
      setBusy(false);
    }
  };

  const end = async () => {
    setBusy(true);
    try {
      const live = await stopTof(host);
      setStatus(live);
      setFrame(null);
      setNotice(null);
      return true;
    } catch (error) {
      setNotice(tofNotice(error, copy));
      return false;
    } finally {
      setBusy(false);
    }
  };

  const changeHz = async (next: number) => {
    setHz(next);
    hzRef.current = next;
    hzReady.current = true;
    if (!streamingRef.current) return;
    const stopped = await end();
    if (stopped) await begin(next);
  };

  const changeFlip = async (nextH: boolean, nextV: boolean) => {
    setHflip(nextH);
    setVflip(nextV);
    try {
      await setTofFlip(host, nextH, nextV);
    } catch (error) {
      setNotice(tofNotice(error, copy));
    }
  };

  return (
    <DeviceSettingFrame title={copy.tof} note={copy.share} back="/device/modules">
      <Notice tone="warn">{notice}</Notice>
      <div className="tof-layout">
        <div>
          <div className="tof-stage">
            <canvas ref={canvasRef} className="tof-map" width={54} height={42} />
            {frame ? null : <p className="tof-empty">{copy.empty}</p>}
          </div>
          <div className="tof-stats">
            <div className="tof-stat">
              <small>{copy.nearest}</small>
              <strong>{distance(status?.minMm ?? null, copy.dash)}</strong>
            </div>
            <div className="tof-stat">
              <small>{copy.mean}</small>
              <strong>{distance(status?.meanMm ?? null, copy.dash)}</strong>
            </div>
            <div className="tof-stat">
              <small>{copy.valid}</small>
              <strong>{status?.validPct == null ? copy.dash : copy.percent(status.validPct)}</strong>
            </div>
            <div className="tof-stat">
              <small>{copy.fps}</small>
              <strong>{rateLabel(status, copy.dash)}</strong>
            </div>
          </div>
          <div className="tof-controls">
            <label>
              {copy.fps}
              <select
                value={hz}
                disabled={busy || !present}
                onChange={(event) => void changeHz(Number(event.target.value))}
              >
                <option value={15}>{copy.hz(15)}</option>
                <option value={30}>{copy.hz(30)}</option>
                <option value={60}>{copy.hz(60)}</option>
              </select>
            </label>
            <label className="tof-check">
              <input
                type="checkbox"
                checked={hflip}
                disabled={busy || !present}
                onChange={(event) => void changeFlip(event.target.checked, vflip)}
              />
              {copy.mirror}
            </label>
            <label className="tof-check">
              <input
                type="checkbox"
                checked={vflip}
                disabled={busy || !present}
                onChange={(event) => void changeFlip(hflip, event.target.checked)}
              />
              {copy.turn}
            </label>
            <button
              type="button"
              className="primary"
              disabled={busy || !present}
              onClick={() => void (streaming ? end() : begin(hzRef.current))}
            >
              {streaming ? copy.stop : copy.start}
            </button>
          </div>
        </div>
        <SheetCard title={copy.path}>
          <SettingRow label={copy.path} value={pathLabel(status, camera2, copy)} />
          <SettingRow label={copy.period} value={period(status?.framePeriodUs ?? null, copy.dash)} />
          <SettingRow
            label={copy.sample}
            value={status?.sampleHz == null ? copy.dash : copy.hz(status.sampleHz)}
          />
          <SettingRow label={copy.zone} value={copy.area(status?.zoneW ?? 54, status?.zoneH ?? 42)} />
        </SheetCard>
      </div>
    </DeviceSettingFrame>
  );
}

function paintDepth(
  canvas: HTMLCanvasElement,
  frame: TofDepth | null,
  markX: number | null,
  markY: number | null,
) {
  const width = frame?.width ?? 54;
  const height = frame?.height ?? 42;
  canvas.width = width;
  canvas.height = height;
  const ctx = canvas.getContext("2d");
  if (!ctx) return;
  const image = ctx.createImageData(width, height);
  const data = image.data;
  if (!frame) {
    for (let index = 0; index < data.length; index += 4) {
      data[index] = 17;
      data[index + 1] = 19;
      data[index + 2] = 24;
      data[index + 3] = 255;
    }
  } else {
    for (let index = 0; index < frame.mm.length; index += 1) {
      const mm = frame.mm[index] ?? 0;
      const offset = index * 4;
      if (mm < 30) {
        data[offset] = 156;
        data[offset + 1] = 163;
        data[offset + 2] = 175;
        data[offset + 3] = 255;
        continue;
      }
      const t = Math.min(1, Math.max(0, (mm - 30) / 3970));
      data[offset] = Math.round(239 + (37 - 239) * t);
      data[offset + 1] = Math.round(68 + (99 - 68) * t);
      data[offset + 2] = Math.round(68 + (235 - 68) * t);
      data[offset + 3] = 255;
    }
  }
  ctx.putImageData(image, 0, 0);
  if (
    frame &&
    markX != null &&
    markY != null &&
    markX >= 0 &&
    markY >= 0 &&
    markX < width &&
    markY < height
  ) {
    ctx.strokeStyle = "#ffffff";
    ctx.lineWidth = 1;
    ctx.strokeRect(markX + 0.5, markY + 0.5, 1, 1);
  }
}

function snapHz(hz: number | null): number {
  if (hz == null || hz <= 15) return 15;
  if (hz <= 30) return 30;
  return 60;
}

function distance(mm: number | null, dash: string): string {
  if (mm == null || mm < 30) return dash;
  if (mm >= 1000) return `${(mm / 1000).toFixed(2)} m`;
  return `${mm} mm`;
}

function period(us: number | null, dash: string): string {
  if (us == null || us <= 0) return dash;
  if (us >= 1000) return `${(us / 1000).toFixed(1)} ms`;
  return `${us} µs`;
}

function rateLabel(status: TofLive | null, dash: string): string {
  if (status?.fps == null) return dash;
  const rate = `${status.fps.toFixed(1)} Hz`;
  return status.frames == null ? rate : `${rate} · ${status.frames}`;
}

function pathLabel(
  status: TofLive | null,
  camera2: boolean,
  copy: Messages["modules"],
): string {
  if (!status) return copy.dash;
  if (!status.present) return copy.missing;
  if (status.streaming) return copy.streaming;
  if (camera2) return copy.occupied;
  return copy.idle;
}

function tofNotice(error: unknown, copy: Messages["modules"]): string {
  if (error instanceof DeviceProtocolError) return copy.absent;
  const detail = error instanceof DeviceHttpError ? error.detail.toLowerCase() : "";
  if (detail.includes("404") || detail.includes("e_noent") || detail.includes("not found")) {
    return copy.absent;
  }
  if (
    detail.includes("409") ||
    detail.includes("e_state") ||
    detail.includes("not possible") ||
    detail.includes("camera") ||
    detail.includes("mipi")
  ) {
    return copy.blocked;
  }
  return copy.failed;
}
