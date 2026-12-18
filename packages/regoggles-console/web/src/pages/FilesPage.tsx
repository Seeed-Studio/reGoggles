import { useCallback, useEffect, useRef, useState } from "react";
import {
  listFiles,
  readAssetBlob,
  readAssetRange,
  readSessionExport,
  recordingsLibrary,
  readThumb,
  fileUrl,
  type DeviceFile,
} from "../client/device";
import { useI18n } from "../i18n/useI18n";
import { formatBytes, percentLabel, storageShare } from "../model/format";
import { isGalleryKind, looksLikeJpeg, moduleTagsFor, tagsFromName } from "../model/media";
import { useBoardStore } from "../store/useBoardStore";
import { Notice, PageFrame } from "./PageFrame";
import { useNotice } from "./useNotice";

type KindFilter = "all" | DeviceFile["kind"];

interface FileRow {
  lead: DeviceFile;
  files: DeviceFile[];
  folder: boolean;
}

interface ExportTask {
  name: string;
  progress: number;
  received: number;
  unknown: boolean;
  paused: boolean;
  done?: boolean;
}

function mediaOf(row: FileRow): DeviceFile[] {
  return row.files.filter((file) => isGalleryKind(file.kind));
}

function coversOf(row: FileRow): DeviceFile[] {
  const photos = mediaOf(row).filter((file) => file.kind === "photo");
  const videos = mediaOf(row).filter((file) => file.kind === "video");
  return [...photos, ...videos].slice(0, 2);
}

function fileCount(row: FileRow): number {
  let count = 0;
  for (const file of row.files) {
    if (file.kind === "folder") {
      count += file.children.filter((child) => child.name.toLowerCase() !== "thumb.jpg").length;
    } else {
      count += 1;
    }
  }
  return count;
}

function isSensorData(item: DeviceFile): boolean {
  if (item.streamRole === "imu") return true;
  const tags = new Set([
    ...tagsFromName(item.title),
    ...item.children.flatMap((child) => tagsFromName(child.name)),
  ]);
  if (tags.has("IMU") || tags.has("TOF")) return true;
  return item.children.some((child) => child.format === "csv" || child.format === "json");
}

function storageParts(files: DeviceFile[]) {
  let video = 0;
  let data = 0;
  let other = 0;
  for (const item of files) {
    if (item.kind === "video") video += item.sizeBytes;
    else if (isSensorData(item)) data += item.sizeBytes;
    else other += item.sizeBytes;
  }
  return { video, data, other };
}

function sessionIdsOf(files: DeviceFile[]): string[] {
  return [
    ...new Set(
      files
        .map((file) => file.sessionId?.trim() ?? "")
        .filter((id) => id.length > 0),
    ),
  ];
}

function zipNameFor(files: DeviceFile[], sessionIds: string[]): string {
  if (sessionIds.length !== 1) return "regoggles-sessions.zip";
  const title = files[0]?.title?.trim() ?? "";
  if (!title) return `${sessionIds[0]}.zip`;
  const base = title.replace(/\.[^.]+$/, "").trim();
  return `${base || title}.zip`;
}

function isCaptureFolder(items: DeviceFile[]): boolean {
  if (items.length > 1 || items[0]?.kind === "folder") return true;
  if (!(items[0]?.sessionId ?? "").trim()) return false;
  return items.some((file) => file.kind === "video");
}

function groupRows(files: DeviceFile[]): FileRow[] {
  const groups = new Map<string, DeviceFile[]>();
  const photos: DeviceFile[] = [];
  for (const file of files) {
    // A still is its own row. Folding it into the video session made the
    // photo disappear behind a recording folder. Other files stay with the
    // session, including parameter files the firmware returns.
    if (file.kind === "photo") {
      photos.push(file);
      continue;
    }
    const key = file.sessionId ?? file.id;
    const list = groups.get(key) ?? [];
    list.push(file);
    groups.set(key, list);
  }
  const rows: FileRow[] = [];
  for (const items of groups.values()) {
    rows.push({
      lead: items[0]!,
      files: items,
      folder: isCaptureFolder(items),
    });
  }
  for (const photo of photos) {
    rows.push({ lead: photo, files: [photo], folder: false });
  }
  // Photos are split out of their session above. Sort afterwards so a new
  // still is not stuck under every recording. Newest capture first.
  rows.sort((a, b) => (b.lead.capturedAt ?? 0) - (a.lead.capturedAt ?? 0));
  return rows;
}

function keepRow(row: FileRow, kind: KindFilter): boolean {
  if (kind === "all") return true;
  if (kind === "folder") return row.folder;
  // 照片只列拍下来的单张。录像会话即使带封面，也不进这个筛选。
  if (kind === "photo") {
    return !row.folder && row.files.some((file) => file.kind === "photo");
  }
  return row.files.some((file) => file.kind === kind);
}

function formatClock(seconds: number): string {
  if (!Number.isFinite(seconds) || seconds < 0) return "0:00";
  const total = Math.floor(seconds);
  return `${Math.floor(total / 60)}:${String(total % 60).padStart(2, "0")}`;
}

const WAVE_BARS = 15;

function wavSampleRate(blob: Blob): Promise<number | null> {
  return blob
    .slice(0, 28)
    .arrayBuffer()
    .then((buffer) => {
      if (buffer.byteLength < 28) return null;
      const view = new DataView(buffer);
      const riff = String.fromCharCode(view.getUint8(0), view.getUint8(1), view.getUint8(2), view.getUint8(3));
      if (riff !== "RIFF") return null;
      const rate = view.getUint32(24, true);
      return rate > 0 ? rate : null;
    })
    .catch(() => null);
}

function AudioStage({
  host,
  file,
  failedLabel,
  onInfo,
}: {
  host: string;
  file: DeviceFile;
  failedLabel: string;
  onInfo: (info: { rate: number | null; duration: number }) => void;
}) {
  const audioRef = useRef<HTMLAudioElement | null>(null);
  const rateRef = useRef<number | null>(null);
  const onInfoRef = useRef(onInfo);
  onInfoRef.current = onInfo;
  const [src, setSrc] = useState<string | null>(null);
  const [failed, setFailed] = useState(false);
  const [playing, setPlaying] = useState(false);
  const [current, setCurrent] = useState(0);
  const [duration, setDuration] = useState(0);

  useEffect(() => {
    let url: string | null = null;
    let alive = true;
    setSrc(null);
    setFailed(false);
    setPlaying(false);
    setCurrent(0);
    setDuration(0);
    void readAssetBlob(host, file.id)
      .then(async (blob) => {
        if (!alive) return;
        const rate = await wavSampleRate(blob);
        if (!alive) return;
        rateRef.current = rate;
        onInfoRef.current({ rate, duration: 0 });
        const typed =
          blob.type.startsWith("audio/") ? blob : new Blob([blob], { type: "audio/wav" });
        url = URL.createObjectURL(typed);
        setSrc(url);
      })
      .catch(() => {
        if (alive) setFailed(true);
      });
    return () => {
      alive = false;
      if (url) URL.revokeObjectURL(url);
    };
  }, [host, file.id]);

  const seek = (value: number) => {
    const node = audioRef.current;
    if (!node) return;
    node.currentTime = value;
    setCurrent(value);
  };

  const toggle = () => {
    const node = audioRef.current;
    if (!node || !src) return;
    if (node.paused) void node.play();
    else node.pause();
  };

  return (
    <div className="audio-stage">
      {src ? (
        <audio
          ref={audioRef}
          src={src}
          preload="metadata"
          onPlay={() => setPlaying(true)}
          onPause={() => setPlaying(false)}
          onEnded={() => setPlaying(false)}
          onTimeUpdate={(event) => setCurrent(event.currentTarget.currentTime)}
          onLoadedMetadata={(event) => {
            const next = event.currentTarget.duration || 0;
            setDuration(next);
            onInfoRef.current({ rate: rateRef.current, duration: next });
          }}
        />
      ) : null}
      <div className="drawer-audio-wave" aria-hidden="true">
        {Array.from({ length: WAVE_BARS }, (_, index) => (
          <i key={index} />
        ))}
      </div>
      <div className="drawer-media-controls">
        <button
          type="button"
          className="audio-play"
          data-drawer-media-toggle=""
          disabled={!src}
          aria-label={playing ? "pause" : "play"}
          onClick={toggle}
        >
          {playing ? (
            <svg viewBox="0 0 24 24" aria-hidden="true">
              <path d="M7 5h3v14H7zM14 5h3v14h-3z" />
            </svg>
          ) : (
            <svg viewBox="0 0 24 24" aria-hidden="true">
              <path d="M9 6.5v11L18 12z" />
            </svg>
          )}
        </button>
        <div
          className="drawer-media-track"
          onPointerDown={(event) => {
            if (duration <= 0) return;
            const rect = event.currentTarget.getBoundingClientRect();
            const ratio = Math.min(1, Math.max(0, (event.clientX - rect.left) / rect.width));
            seek(ratio * duration);
          }}
        >
          <i style={{ width: `${duration > 0 ? (current / duration) * 100 : 0}%` }} />
        </div>
        <span>
          {formatClock(current)} / {formatClock(duration)}
        </span>
      </div>
      {failed ? <p className="audio-failed">{failedLabel}</p> : null}
    </div>
  );
}

function VideoStage({
  host,
  file,
  failedLabel,
  onRatio,
}: {
  host: string;
  file: DeviceFile;
  failedLabel: string;
  onRatio?: (ratio: number) => void;
}) {
  const direct = fileUrl(host, file.id);
  const [src, setSrc] = useState(direct);
  const [poster, setPoster] = useState<string | null>(null);
  const [ready, setReady] = useState(false);
  const [failed, setFailed] = useState(false);
  const blobUrl = useRef<string | null>(null);
  const posterUrl = useRef<string | null>(null);
  const alive = useRef(true);

  useEffect(() => {
    alive.current = true;
    setSrc(direct);
    setPoster(null);
    setReady(false);
    setFailed(false);
    void readThumb(host, file.id).then((bytes) => {
      if (!alive.current || !bytes) return;
      const url = URL.createObjectURL(new Blob([asBuffer(bytes)], { type: "image/jpeg" }));
      posterUrl.current = url;
      setPoster(url);
    });
    return () => {
      alive.current = false;
      if (blobUrl.current) {
        URL.revokeObjectURL(blobUrl.current);
        blobUrl.current = null;
      }
      if (posterUrl.current) {
        URL.revokeObjectURL(posterUrl.current);
        posterUrl.current = null;
      }
    };
  }, [direct, host, file.id]);

  const fallbackBlob = () => {
    if (blobUrl.current || !alive.current) return;
    void readAssetBlob(host, file.id)
      .then((blob) => {
        if (!alive.current) return;
        const typed =
          blob.type.includes("video") || blob.type.includes("mp4")
            ? blob
            : new Blob([blob], { type: "video/mp4" });
        const url = URL.createObjectURL(typed);
        blobUrl.current = url;
        setSrc(url);
        setReady(false);
      })
      .catch(() => {
        if (alive.current) setFailed(true);
      });
  };

  if (failed) {
    return (
      <div className="file-stage-wait is-failed">
        <span>{failedLabel}</span>
      </div>
    );
  }

  return (
    <div className="file-stage-video">
      {ready || poster ? null : <b className="file-stage-spinner" aria-hidden="true" />}
      <video
        key={src}
        src={src}
        poster={poster ?? undefined}
        controls
        playsInline
        autoPlay
        preload="auto"
        onLoadedMetadata={(event) => {
          const video = event.currentTarget;
          if (video.videoWidth > 0 && video.videoHeight > 0) {
            onRatio?.(video.videoWidth / video.videoHeight);
          }
        }}
        onLoadedData={() => setReady(true)}
        onCanPlay={(event) => {
          setReady(true);
          void event.currentTarget.play().catch(() => undefined);
        }}
        onError={() => {
          if (src === direct) fallbackBlob();
          else setFailed(true);
        }}
      />
    </div>
  );
}

function asBuffer(bytes: Uint8Array): ArrayBuffer {
  const copy = new Uint8Array(bytes.byteLength);
  copy.set(bytes);
  return copy.buffer;
}

function saveChunks(chunks: Uint8Array[], name: string) {
  const blob = new Blob(chunks.map(asBuffer));
  const url = URL.createObjectURL(blob);
  const link = document.createElement("a");
  link.href = url;
  link.download = name;
  link.rel = "noreferrer";
  document.body.append(link);
  link.click();
  link.remove();
  window.setTimeout(() => URL.revokeObjectURL(url), 1000);
}

type SaveStream = {
  write: (data: BufferSource) => Promise<void>;
  close: () => Promise<void>;
  abort: () => Promise<void>;
};

function acceptFor(name: string): Record<string, string[]> {
  const ext = name.slice(Math.max(0, name.lastIndexOf("."))).toLowerCase();
  if (ext === ".zip") return { "application/zip": [".zip"] };
  if (ext === ".mp4") return { "video/mp4": [".mp4"] };
  if (ext === ".wav") return { "audio/wav": [".wav"] };
  if (ext === ".jpg" || ext === ".jpeg") return { "image/jpeg": [".jpg", ".jpeg"] };
  return { "application/octet-stream": [ext || ".bin"] };
}

async function pickSaveStream(name: string): Promise<SaveStream | "cancel" | null> {
  const picker = window as unknown as {
    showSaveFilePicker?: (options: {
      suggestedName?: string;
      types?: { description: string; accept: Record<string, string[]> }[];
    }) => Promise<{ createWritable: () => Promise<SaveStream> }>;
  };
  if (typeof picker.showSaveFilePicker !== "function") return null;
  try {
    const handle = await picker.showSaveFilePicker({
      suggestedName: name,
      types: [{ description: name, accept: acceptFor(name) }],
    });
    return await handle.createWritable();
  } catch (error) {
    if (error instanceof DOMException && error.name === "AbortError") return "cancel";
    return null;
  }
}

async function finishSave(stream: SaveStream | null, chunks: Uint8Array[], name: string) {
  if (stream) {
    await stream.close();
    return;
  }
  if (chunks.length === 0) return;
  saveChunks(chunks, name);
}

function FileThumb({
  host,
  file,
  coverIds,
  count,
}: {
  host: string;
  file: DeviceFile;
  coverIds: string[];
  count?: number;
}) {
  const [urls, setUrls] = useState<string[]>([]);
  const coverKey = coverIds.join(",");
  useEffect(() => {
    let alive = true;
    const created: string[] = [];
    const targets =
      file.kind === "folder" ? coverIds : file.kind === "audio" || file.kind === "data" ? [] : [file.id];
    void (async () => {
      const next: string[] = [];
      for (const id of targets) {
        const bytes = await readThumb(host, id);
        if (!bytes || !looksLikeJpeg(bytes)) continue;
        const url = URL.createObjectURL(new Blob([asBuffer(bytes)], { type: "image/jpeg" }));
        created.push(url);
        next.push(url);
      }
      if (alive) setUrls(next);
    })();
    return () => {
      alive = false;
      created.forEach((url) => URL.revokeObjectURL(url));
    };
  }, [host, file.id, file.kind, coverKey]);

  if (file.kind === "folder") {
    return (
      <b className="file-thumb drawer-file-thumb folder">
        {urls[0] ? <img src={urls[0]} alt="" /> : <span />}
        {urls[1] ? <img src={urls[1]} alt="" /> : <span />}
        {count != null && count > 0 ? <i>{count}</i> : null}
      </b>
    );
  }
  if (file.kind === "audio" || file.kind === "data") {
    return (
      <b className="file-thumb drawer-file-thumb audio" aria-hidden="true">
        <svg viewBox="0 0 24 24">
          <path d="M3 12h3l2-5 3 10 3-8 2 3h5" />
        </svg>
      </b>
    );
  }
  if (file.kind === "photo") {
    return urls[0] ? (
      <b className="file-thumb drawer-file-thumb photo">
        <img src={urls[0]} alt="" />
      </b>
    ) : (
      <b className="file-thumb drawer-file-thumb photo" />
    );
  }
  return (
    <b className="file-thumb drawer-file-thumb video">
      {urls[0] ? <img src={urls[0]} alt="" /> : null}
      <svg viewBox="0 0 24 24" aria-hidden="true">
        <path d="M9 7l8 5-8 5z" />
      </svg>
    </b>
  );
}

export function FilesPage() {
  const host = useBoardStore((state) => state.host);
  const facts = useBoardStore((state) => state.facts);
  const { t } = useI18n();
  const { notice, tone, run, clear } = useNotice();
  const [files, setFiles] = useState<DeviceFile[] | null>(null);
  const [listing, setListing] = useState(true);
  const [folder, setFolder] = useState<FileRow | null>(null);
  const [open, setOpen] = useState<DeviceFile | null>(null);
  const [videoRatio, setVideoRatio] = useState<number | null>(null);
  const [photoRatio, setPhotoRatio] = useState<number | null>(null);
  const [audioInfo, setAudioInfo] = useState<{ rate: number | null; duration: number } | null>(null);
  const [selecting, setSelecting] = useState(false);
  const [picked, setPicked] = useState<string[]>([]);
  const [kind, setKind] = useState<KindFilter>("all");
  const [exportTask, setExportTask] = useState<ExportTask | null>(null);
  const exportRef = useRef<{
    queue: DeviceFile[];
    index: number;
    offset: number;
    chunks: Uint8Array[];
    abort: AbortController | null;
    paused: boolean;
    cancelled: boolean;
    writable: SaveStream | null;
    resume: (() => void) | null;
  }>({
    queue: [],
    index: 0,
    offset: 0,
    chunks: [],
    abort: null,
    paused: false,
    cancelled: false,
    writable: null,
    resume: null,
  });
  const share = storageShare(facts?.storageUsed ?? null, facts?.storageTotal ?? null);
  const storageLabel =
    facts?.storageUsed == null || facts.storageTotal == null
      ? t.chrome.unknown
      : `${formatBytes(facts.storageUsed)} / ${formatBytes(facts.storageTotal)}`;
  const listedFiles = (files ?? []).filter((file) => !file.modalityTags.includes("music"));
  const parts = storageParts(listedFiles);

  const loadGeneration = useRef(0);
  const loadRetry = useRef<number | null>(null);
  const load = useCallback(() => {
    if (loadRetry.current != null) window.clearTimeout(loadRetry.current);
    const generation = ++loadGeneration.current;
    setListing(true);
    let latest = 0;
    const apply = (next: DeviceFile[], reset: boolean, ticket: number) => {
      if (generation !== loadGeneration.current || ticket < latest) return;
      latest = ticket;
      setFiles(next);
      if (next.length > 0) setListing(false);
      if (!reset) return;
      setFolder(null);
      setOpen(null);
      setSelecting(false);
      setPicked([]);
    };
    void run(async () => {
      apply(await listFiles(host), true, 1);
    });
    // files.list can answer with the previous index while a rescan is still
    // running, so a photo that just landed is missing until the next read.
    loadRetry.current = window.setTimeout(() => {
      loadRetry.current = null;
      void listFiles(host)
        .then((next) => apply(next, false, 2))
        .catch(() => undefined)
        .finally(() => {
          if (generation === loadGeneration.current) setListing(false);
        });
    }, 1200);
  }, [host, run]);

  useEffect(() => {
    setFiles(null);
    setListing(true);
    setFolder(null);
    setOpen(null);
    setSelecting(false);
    setPicked([]);
    setKind("all");
    load();
    return () => {
      loadGeneration.current += 1;
      if (loadRetry.current != null) window.clearTimeout(loadRetry.current);
    };
  }, [load]);

  useEffect(() => {
    setVideoRatio(null);
    setPhotoRatio(null);
    setAudioInfo(null);
  }, [open?.id]);

  const recording = Boolean(facts?.recording);
  const wasRecording = useRef(false);
  useEffect(() => {
    if (wasRecording.current && !recording) load();
    wasRecording.current = recording;
  }, [recording, load]);

  const rows = folder
    ? folder.files.map((file) => ({ lead: file, files: [file], folder: false }))
    : groupRows(listedFiles).filter((row) => keepRow(row, kind));
  const pickable = rows.map((row) => row.lead);
  const media = open && open.kind === "photo" ? fileUrl(host, open.id) : null;

  const togglePick = (id: string) => {
    setPicked((current) => (current.includes(id) ? current.filter((item) => item !== id) : [...current, id]));
  };

  const openListed = (row: FileRow) => {
    if (selecting) {
      togglePick(row.lead.id);
      return;
    }
    if (row.folder) {
      setFolder(row);
      setOpen(null);
      return;
    }
    setOpen(row.lead);
  };

  const filesForIds = (ids: string[]): DeviceFile[] => {
    const chosen: DeviceFile[] = [];
    const source = files ?? [];
    const grouped = groupRows(source);
    for (const id of ids) {
      const row = grouped.find((item) => item.lead.id === id);
      if (row?.folder) {
        chosen.push(...row.files);
        continue;
      }
      const match = source.find((item) => item.id === id);
      if (match && match.kind !== "folder") chosen.push(match);
    }
    return chosen;
  };

  const report = (name: string, received: number, total: number | null) => {
    const job = exportRef.current;
    const done = job.queue.slice(0, job.index).reduce((sum, file) => sum + file.sizeBytes, 0);
    const queued = job.queue.reduce((sum, file) => sum + file.sizeBytes, 0);
    const overall = queued > 0 ? queued : total != null && total > 0 ? total : 0;
    const got = done + received;
    const progress = overall > 0 ? Math.min(1, got / overall) : 0;
    setExportTask({
      name,
      progress,
      received: got,
      unknown: overall <= 0,
      paused: job.paused,
    });
  };

  const wakeExport = () => {
    const job = exportRef.current;
    const resume = job.resume;
    job.resume = null;
    resume?.();
  };

  const waitIfPaused = async () => {
    const job = exportRef.current;
    while (job.paused && !job.cancelled) {
      await new Promise<void>((resolve) => {
        job.resume = resolve;
      });
    }
  };

  const finishBar = (name: string, received: number) => {
    setExportTask({
      name,
      progress: 1,
      received,
      unknown: false,
      paused: false,
      done: true,
    });
    window.setTimeout(() => {
      setExportTask((current) => (current?.done ? null : current));
    }, 1800);
  };

  const pumpFile = async () => {
    const job = exportRef.current;
    const file = job.queue[job.index];
    if (!file) {
      setExportTask(null);
      return;
    }
    job.abort = new AbortController();
    try {
      const response = await readAssetRange(host, file.id, job.offset, job.abort.signal);
      if (job.offset > 0 && response.status === 200) {
        job.chunks = [];
        job.offset = 0;
      }
      const totalHeader = Number(response.headers.get("content-length") ?? "");
      const total = Number.isFinite(totalHeader) && totalHeader > 0 ? job.offset + totalHeader : file.sizeBytes;
      if (!response.body) throw new Error("empty");
      const reader = response.body.getReader();
      while (true) {
        const chunk = await reader.read();
        if (chunk.done) break;
        if (job.writable) await job.writable.write(chunk.value);
        else job.chunks.push(chunk.value);
        job.offset += chunk.value.byteLength;
        report(file.title, job.offset, total);
      }
      await finishSave(job.writable, job.chunks, file.title);
      job.writable = null;
      job.index += 1;
      job.offset = 0;
      job.chunks = [];
      if (job.index >= job.queue.length) {
        finishBar(file.title, job.offset);
        return;
      }
      await pumpFile();
    } catch (error) {
      if (job.cancelled) {
        setExportTask(null);
        return;
      }
      if (job.paused || (error instanceof DOMException && error.name === "AbortError")) {
        job.paused = true;
        report(file.title, job.offset, file.sizeBytes);
        return;
      }
      throw error;
    }
  };

  const startZip = (ids: string[], name = ids.length === 1 ? `${ids[0]}.zip` : "regoggles-sessions.zip") => {
    void (async () => {
      let writable: SaveStream | null | "cancel" = null;
      try {
        writable = await pickSaveStream(name);
      } catch {
        writable = null;
      }
      if (writable === "cancel") return;
      const job = exportRef.current;
      job.queue = [];
      job.index = 0;
      job.offset = 0;
      job.chunks = [];
      job.paused = false;
      job.cancelled = false;
      job.resume = null;
      job.writable = writable;
      clear();
      setExportTask({ name, progress: 0, received: 0, unknown: true, paused: false });
      void run(async () => {
        let ok = false;
        try {
          job.abort = new AbortController();
          const response = await readSessionExport(host, ids, job.abort.signal);
          if (!response.ok || !response.body) throw new Error("empty");
          const totalHeader = Number(response.headers.get("content-length") ?? "");
          const total = Number.isFinite(totalHeader) && totalHeader > 0 ? totalHeader : null;
          const reader = response.body.getReader();
          while (true) {
            if (job.cancelled) return;
            await waitIfPaused();
            if (job.cancelled) return;
            const chunk = await reader.read();
            if (chunk.done) break;
            if (job.writable) await job.writable.write(chunk.value);
            else job.chunks.push(chunk.value);
            job.offset += chunk.value.byteLength;
            report(name, job.offset, total);
            if (job.paused) continue;
            if (total != null && job.offset >= total) break;
          }
          if (job.cancelled) {
            await job.writable?.abort().catch(() => undefined);
            job.writable = null;
            return;
          }
          if (!job.writable && job.chunks.length === 0) return;
          await finishSave(job.writable, job.chunks, name);
          job.writable = null;
          ok = true;
          finishBar(name, job.offset);
          return t.files.exportDone;
        } catch (error) {
          await job.writable?.abort().catch(() => undefined);
          job.writable = null;
          if (job.cancelled || job.paused) return;
          throw error;
        } finally {
          if (job.cancelled || (!ok && !job.paused)) setExportTask(null);
        }
      });
    })();
  };

  const startExport = (queue: DeviceFile[]) => {
    const media = queue.filter((file) => file.kind !== "folder");
    if (media.length === 0) return;
    const sessionIds = sessionIdsOf(media);
    if (
      recordingsLibrary() &&
      media.length > 1 &&
      sessionIds.length > 0 &&
      sessionIds.length <= 20 &&
      media.every((file) => {
        const id = file.sessionId?.trim() ?? "";
        return id.length > 0 && sessionIds.includes(id);
      })
    ) {
      startZip(sessionIds, zipNameFor(media, sessionIds));
      return;
    }
    const file = media[0]!;
    void (async () => {
      let writable: SaveStream | null | "cancel" = null;
      try {
        writable = await pickSaveStream(file.title);
      } catch {
        writable = null;
      }
      if (writable === "cancel") return;
      const job = exportRef.current;
      job.queue = [file];
      job.index = 0;
      job.offset = 0;
      job.chunks = [];
      job.paused = false;
      job.cancelled = false;
      job.resume = null;
      job.writable = writable;
      clear();
      setExportTask({
        name: file.title,
        progress: 0,
        received: 0,
        unknown: file.sizeBytes <= 0,
        paused: false,
      });
      void run(async () => {
        let ok = false;
        try {
          await pumpFile();
          if (!exportRef.current.paused && !exportRef.current.cancelled) {
            ok = true;
            return t.files.exportDone;
          }
        } catch (error) {
          if (!exportRef.current.paused) {
            await exportRef.current.writable?.abort().catch(() => undefined);
            exportRef.current.writable = null;
          }
          throw error;
        } finally {
          if (!ok && !exportRef.current.paused && !exportRef.current.cancelled) {
            setExportTask(null);
          }
        }
      });
    })();
  };

  const toggleExport = () => {
    const job = exportRef.current;
    if (!exportTask || exportTask.done) return;
    if (job.paused || exportTask.paused) {
      job.paused = false;
      job.cancelled = false;
      setExportTask((current) => (current ? { ...current, paused: false } : current));
      const waiting = job.resume != null;
      wakeExport();
      if (!waiting && job.queue.length > 0) void pumpFile();
      return;
    }
    job.paused = true;
    setExportTask((current) => (current ? { ...current, paused: true } : current));
    if (job.queue.length > 0) job.abort?.abort();
  };

  const cancelExport = () => {
    const job = exportRef.current;
    job.cancelled = true;
    job.paused = false;
    job.queue = [];
    job.index = 0;
    job.offset = 0;
    job.chunks = [];
    wakeExport();
    job.abort?.abort();
    void job.writable?.abort().catch(() => undefined);
    job.writable = null;
    setExportTask(null);
    clear();
  };

  const exportPicked = () => {
    startExport(filesForIds(picked));
    setSelecting(false);
    setPicked([]);
  };

  const filters: KindFilter[] = ["all", "video", "photo", "audio", "folder"];

  return (
    <PageFrame chrome={false}>
      <div data-drawer-pane="files" className="is-active">
      {open ? (
        <section className="file-detail drawer-file-detail">
          <div className="file-detail-head drawer-file-detail-head">
            <button type="button" className="file-back drawer-file-back" onClick={() => setOpen(null)} aria-label={folder ? t.files.backFolder : t.files.back}>
              <svg viewBox="0 0 24 24" aria-hidden="true">
                <path d="m14 5-7 7 7 7M8 12h10" />
              </svg>
            </button>
            <div>
              <span className="eyebrow">{t.files[open.kind]}</span>
              <h3>{open.title}</h3>
            </div>
            {open.kind === "data" ? null : (
              <button
                type="button"
                className="file-download-icon drawer-download-icon"
                aria-label={t.files.downloadPc}
                title={t.files.downloadPc}
                onClick={() => startExport([open])}
              >
                <svg viewBox="0 0 24 24" aria-hidden="true">
                  <path d="M12 3v12m0 0 4-4m-4 4-4-4M4 16v4h16v-4" />
                </svg>
              </button>
            )}
          </div>
          <div
            className={
              open.kind === "data"
                ? "file-stage"
                : `file-stage drawer-file-detail-visual${open.kind === "audio" ? " is-audio" : open.kind === "video" ? " is-video" : ""}`
            }
            style={
              open.kind === "video" && videoRatio != null
                ? { aspectRatio: String(videoRatio) }
                : open.kind === "photo" && photoRatio != null
                  ? {
                      aspectRatio: String(photoRatio),
                      width: `min(100%, calc(min(495px, calc(100vh - 300px)) * ${photoRatio}))`,
                    }
                  : undefined
            }
          >
            {open.kind === "photo" ? (
              media ? (
                <img
                  src={media}
                  alt={open.title}
                  onLoad={(event) => {
                    const image = event.currentTarget;
                    if (image.naturalWidth > 0 && image.naturalHeight > 0) {
                      setPhotoRatio(image.naturalWidth / image.naturalHeight);
                    }
                  }}
                />
              ) : null
            ) : open.kind === "audio" ? (
              <AudioStage
                host={host}
                file={open}
                failedLabel={t.files.audioFailed}
                onInfo={setAudioInfo}
              />
            ) : open.kind === "data" ? (
              <p>{open.title}</p>
            ) : (
              <VideoStage
                host={host}
                file={open}
                failedLabel={t.files.videoFailed}
                onRatio={setVideoRatio}
              />
            )}
          </div>
          <p className="file-meta">
            {open.kind === "audio"
              ? [
                  open.title.split(".").pop()?.toUpperCase() || "WAV",
                  audioInfo?.rate ? `${Math.round(audioInfo.rate / 1000)} kHz` : null,
                  formatBytes(open.sizeBytes),
                  audioInfo && audioInfo.duration > 0 ? formatClock(audioInfo.duration) : null,
                ]
                  .filter(Boolean)
                  .join(" · ")
              : `${t.files[open.kind]}${open.sessionId ? ` · ${open.sessionId}` : ""} · ${formatBytes(open.sizeBytes)}`}
          </p>
        </section>
      ) : (
        <>
          {folder ? null : (
            <div className="drawer-section-head">
              <h3>{t.files.recent}</h3>
              {share != null ? <small>{t.files.used(percentLabel(share, ""))}</small> : null}
            </div>
          )}
          <section className="storage-card web-file-storage" aria-label={t.files.storage}>
            <div className="storage-head web-file-storage-head">
              <div>
                <small>{t.files.storage}</small>
                <strong>{storageLabel}</strong>
              </div>
              <b>{percentLabel(share, t.chrome.unknown)}</b>
            </div>
            <div
              className="storage-track web-file-storage-track"
              role="progressbar"
              aria-label={t.files.storage}
              aria-valuenow={share ?? 0}
              aria-valuemin={0}
              aria-valuemax={100}
            >
              <span style={{ width: `${share ?? 0}%` }} />
            </div>
            <p className="storage-split">
              {t.files.storageBreakdown(
                formatBytes(parts.video),
                formatBytes(parts.data),
                formatBytes(parts.other),
              )}
            </p>
            {facts?.storageReserveMb != null &&
            facts.storageUsed != null &&
            facts.storageTotal != null &&
            facts.storageTotal - facts.storageUsed < facts.storageReserveMb * 1024 * 1024 ? (
              <p className="storage-split">{t.files.storageFloor(facts.storageReserveMb)}</p>
            ) : null}
          </section>
          {exportTask ? (
            <section className="export-task">
              <span>
                <strong>
                  {exportTask.done
                    ? t.files.exportDone
                    : exportTask.paused
                      ? t.files.exportPausedTitle
                      : t.files.exportProgress(exportTask.name)}
                </strong>
                <small>
                  {exportTask.done
                    ? formatBytes(exportTask.received)
                    : exportTask.paused && !exportTask.unknown
                      ? t.files.exportPausedDetail(Math.round(exportTask.progress * 100))
                      : exportTask.unknown
                        ? t.files.exportReceived(formatBytes(exportTask.received))
                        : t.files.percentValue(Math.round(exportTask.progress * 100))}
                </small>
              </span>
              <b>
                {exportTask.done || !exportTask.unknown
                  ? t.files.percentValue(Math.round(exportTask.progress * 100))
                  : formatBytes(exportTask.received)}
              </b>
              {exportTask.done ? null : (
                <>
                  <button
                    type="button"
                    className={exportTask.paused ? "is-play" : undefined}
                    aria-label={exportTask.paused ? t.files.resumeExport : t.files.pauseExport}
                    title={exportTask.paused ? t.files.resumeExport : t.files.pauseExport}
                    onClick={toggleExport}
                  >
                    {exportTask.paused ? (
                      <svg viewBox="0 0 24 24" aria-hidden="true">
                        <path d="M8 5v14l11-7z" />
                      </svg>
                    ) : (
                      <svg viewBox="0 0 24 24" aria-hidden="true">
                        <path d="M7 5h3v14H7zM14 5h3v14h-3z" />
                      </svg>
                    )}
                  </button>
                  <button
                    type="button"
                    aria-label={t.settings.cancel}
                    title={t.settings.cancel}
                    onClick={cancelExport}
                  >
                    <svg viewBox="0 0 24 24" aria-hidden="true">
                      <path d="M6.3 5 5 6.3 10.7 12 5 17.7 6.3 19 12 13.3 17.7 19 19 17.7 13.3 12 19 6.3 17.7 5 12 10.7z" />
                    </svg>
                  </button>
                </>
              )}
              <em className={exportTask.unknown && !exportTask.done && !exportTask.paused ? "is-busy" : undefined}>
                <i
                  style={{
                    width:
                      exportTask.unknown && !exportTask.done
                        ? "32%"
                        : `${Math.round(exportTask.progress * 100)}%`,
                  }}
                />
              </em>
            </section>
          ) : null}
          <div className="file-toolbar web-file-select-toolbar">
            {pickable.length > 0 ? (
              selecting ? (
                <>
                  <button
                    type="button"
                    className="primary"
                    disabled={picked.length === 0}
                    onClick={exportPicked}
                  >
                    {t.files.exportSelected(picked.length)}
                  </button>
                  <button
                    type="button"
                    onClick={() => {
                      const ids = pickable.map((file) => file.id);
                      const allPicked = ids.length > 0 && ids.every((id) => picked.includes(id));
                      setPicked(allPicked ? [] : ids);
                    }}
                  >
                    {pickable.length > 0 &&
                    pickable.every((file) => picked.includes(file.id))
                      ? t.files.clearSelect
                      : t.files.selectAll}
                  </button>
                  <button
                    type="button"
                    onClick={() => {
                      setSelecting(false);
                      setPicked([]);
                    }}
                  >
                    {t.settings.cancel}
                  </button>
                </>
              ) : (
                <button type="button" onClick={() => setSelecting(true)}>
                  {t.files.select}
                </button>
              )
            ) : null}
            {folder ? (
              <button type="button" className="file-back" onClick={() => setFolder(null)}>
                <svg viewBox="0 0 24 24" aria-hidden="true">
                  <path d="m14 5-7 7 7 7M8 12h10" />
                </svg>
                <span>{t.files.back}</span>
              </button>
            ) : (
              <div className="file-filters" role="tablist" aria-label={t.files.title}>
                {filters.map((value) => (
                  <button
                    key={value}
                    type="button"
                    role="tab"
                    aria-selected={kind === value}
                    className={kind === value ? "is-active" : undefined}
                    onClick={() => setKind(value)}
                  >
                    {t.files[value]}
                  </button>
                ))}
              </div>
            )}
            <button type="button" className="quiet" onClick={load}>
              {t.files.refresh}
            </button>
          </div>
          {rows.length > 0 ? (
            <div className="file-rows drawer-file-list">
              {rows.map((row) => {
                const file = row.lead;
                const packed = row.folder;
                const nested = packed ? fileCount(row) : 0;
                const checked = picked.includes(file.id);
                const tags = packed ? moduleTagsFor(row.files) : [];
                const kindLabel = packed ? t.files.folder : t.files[file.kind];
                const size = packed
                  ? row.files.reduce((sum, entry) => sum + entry.sizeBytes, 0)
                  : file.sizeBytes;
                return (
                  <div
                    key={file.id}
                    className={checked ? "file-row picked web-selectable-file" : "file-row web-selectable-file"}
                  >
                    {selecting ? (
                      <input
                        type="checkbox"
                        checked={checked}
                        aria-label={file.title}
                        onChange={() => togglePick(file.id)}
                      />
                    ) : null}
                    <button type="button" onClick={() => openListed(row)}>
                      <FileThumb
                        host={host}
                        file={packed ? { ...file, kind: "folder" } : file}
                        coverIds={coversOf(row).map((cover) => cover.id)}
                        count={nested || undefined}
                      />
                      <span>
                        {packed ? file.sessionId || file.title : file.title}
                        <small>
                          {kindLabel}
                          {nested ? ` · ${nested}` : ""}
                          {` · ${formatBytes(size)}`}
                        </small>
                        {tags.length > 0 ? (
                          <em className="file-tags">
                            {tags.map((tag) => (
                              <b key={tag}>{tag}</b>
                            ))}
                          </em>
                        ) : null}
                      </span>
                      <i>›</i>
                    </button>
                  </div>
                );
              })}
            </div>
          ) : listing || files === null ? (
            <div className="file-list-loading" role="status">
              <i aria-hidden="true" />
              <span>{t.files.loading}</span>
            </div>
          ) : folder ? (
            <p>{t.files.folderEmpty}</p>
          ) : (
            <div className="file-empty">
              <img src="/files/empty.svg" alt="" />
            </div>
          )}
        </>
      )}
      <Notice tone={tone} onClose={clear}>
        {notice}
      </Notice>
      </div>
    </PageFrame>
  );
}
