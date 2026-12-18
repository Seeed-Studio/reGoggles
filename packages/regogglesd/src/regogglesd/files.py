"""Session library: list / delete / download / export the capture session
dirs under /mnt/UDISK/recordings/<id>/ — session.json (written by the
capture orchestrator) plus whatever tracks it recorded: cam<N>-*.mp4,
audio.wav, imu<N>.rgimu and their .timing sidecars.

The directory is the truth: a listing is built from the files that are
there, the manifest only adds what the orchestrator knows (state,
types, errors). Download is a file route (httpd streams it with
Range/206), so this module never reads file bodies into RAM on the
62 MB device.
"""
from __future__ import annotations

import json
import os
import re
import shutil
import struct
import threading
import time

REC_ROOT = "/mnt/UDISK/recordings"
_ID_RE = re.compile(r"^[A-Za-z0-9_\-]{1,32}$")
_FILE_RE = re.compile(r"^[A-Za-z0-9_\-]{1,64}\.(mp4|json|jpg|wav|rgimu|rgtof|timing|error)$")
KIND = {"mp4": "video", "jpg": "image", "wav": "audio", "rgimu": "imu", "rgtof": "tof",
        "timing": "timing", "error": "error", "json": "manifest"}
_CTYPE = {"mp4": "video/mp4", "json": "application/json", "jpg": "image/jpeg",
          "wav": "audio/wav", "rgimu": "application/octet-stream",
          "rgtof": "application/octet-stream",
          "timing": "text/plain", "error": "text/plain"}
TYPE_ORDER = ("video0", "video1", "photo0", "photo1", "audio", "imu0", "imu1", "tof")
_RESERVE_MB = 128
_STOP_MB = 64


def reserve_mb() -> int:
    try:
        v = int(os.environ.get("RG_STORAGE_RESERVE_MB", _RESERVE_MB))
        return max(0, v)
    except ValueError:
        return _RESERVE_MB


def stop_mb() -> int:
    try:
        v = int(os.environ.get("RG_STORAGE_STOP_MB", _STOP_MB))
        return max(0, v)
    except ValueError:
        return _STOP_MB


def _valid_id(rid: str) -> bool:
    return bool(_ID_RE.match(rid or ""))


def _session_dir(rid: str) -> str | None:
    if not _valid_id(rid):
        return None
    d = os.path.join(REC_ROOT, rid)
    return d if os.path.isdir(d) else None


def _read_manifest(d: str) -> dict:
    try:
        with open(os.path.join(d, "session.json"), encoding="utf-8") as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


def _dir_size(d: str) -> int:
    total = 0
    try:
        for e in os.scandir(d):
            if e.is_file(follow_symlinks=False):
                total += e.stat(follow_symlinks=False).st_size
    except OSError:
        pass
    return total


def _space() -> tuple[int, int]:
    """(total_mb, free_mb) of the recording volume."""
    try:
        st = os.statvfs(REC_ROOT if os.path.isdir(REC_ROOT) else "/mnt/UDISK")
        return st.f_blocks * st.f_frsize // (1024 * 1024), \
            st.f_bavail * st.f_frsize // (1024 * 1024)
    except OSError:
        return -1, -1


# Listing cost matters: the console polls this route while recording, and
# on this single-core device flash metadata reads steal the capture
# loop's time (bench: a full rescan every poll cost 2-3 video frames per
# minute in dual mode). Two layers: a closed session is rescanned only
# when its dir changed (seal renames bump the mtime) and for its first
# hour; after that only the API can change it. And the listing itself is
# served from the previous result while a background thread refreshes it.
_CACHE: dict[str, tuple[int, int, float, dict]] = {}   # rid → mtime_ns, size, scanned_at, entry
_IMMUTABLE_AFTER_S = 3600
_LIST = {"data": None, "at": 0.0, "busy": False, "dirty": False,
         "lock": threading.Lock()}
_DEL_LOCK = threading.Lock()   # two deletes of one session: the loser gets 404


def note_event(name, data=None) -> None:
    """Bus events that change the listing: the next call scans now
    (read-your-writes after a track or a session changes state)."""
    if not str(name).startswith(("camera.record", "camera.photo", "capture.state", "audio.state")):
        return
    with _LIST["lock"]:
        _LIST["dirty"] = True


def _list_one(rid: str, now: float) -> dict | None:
    d = _session_dir(rid)
    if not d:
        return None
    hit = _CACHE.get(rid)
    if hit and hit[2]["state"] != "recording" and now - hit[3] > _IMMUTABLE_AFTER_S:
        return hit[2]
    try:
        st = os.stat(d)
    except OSError:
        return None
    if hit and hit[0] == st.st_mtime_ns and hit[1] == st.st_size:
        return hit[2]
    entry = _scan_one(d, rid)
    if entry and entry["state"] != "recording":
        _CACHE[rid] = (st.st_mtime_ns, st.st_size, entry, now)
    return entry


def _mp4_seconds(path: str) -> float | None:
    """Duration from the top-level mvhd (a few small reads; the moov may sit
    before or after the mdat)."""
    try:
        size = os.path.getsize(path)
        with open(path, "rb") as f:
            off = 0
            while off + 8 <= size:
                f.seek(off)
                n, typ = struct.unpack(">I4s", f.read(8))
                head = 8
                if n == 1:
                    n = struct.unpack(">Q", f.read(8))[0]
                    head = 16
                elif n == 0:
                    n = size - off
                if n < head:
                    return None
                if typ == b"moov":
                    moov = f.read(min(n - head, 1 << 20))
                    i = moov.find(b"mvhd")
                    if i < 4:
                        return None
                    box = moov[i - 4:]
                    if box[8] == 1:
                        scale, dur = struct.unpack(">IQ", box[28:40])
                    else:
                        scale, dur = struct.unpack(">II", box[20:28])
                    return round(dur / scale, 3) if scale else None
                off += n
    except (OSError, struct.error):
        return None
    return None


def session_files(d: str, manifest: bool = False) -> list[dict]:
    """The session's files, name-sorted: name, size, kind and (mp4, wav)
    the media seconds. Files still being written are never part of it;
    session.json (kind manifest) only when asked — the manifest does
    not list itself, the library listing does."""
    out = []
    try:
        entries = sorted(os.scandir(d), key=lambda x: x.name)
    except OSError:
        return out
    for e in entries:
        name = e.name
        if not e.is_file(follow_symlinks=False) or name.endswith((".part", ".tmp")) \
                or (name == "session.json" and not manifest):
            continue
        ext = name.rsplit(".", 1)[-1]
        size = e.stat(follow_symlinks=False).st_size
        f = {"name": name, "size": size, "kind": KIND.get(ext, "data")}
        if ext == "mp4":
            sec = _mp4_seconds(e.path)
            if sec is not None:
                f["seconds"] = sec
        elif ext == "wav" and name == "audio.wav":
            f["seconds"] = round(max(0, size - 44) / (16000 * 4 * 2), 2)
        out.append(f)
    return out


def _scan_one(d: str, rid: str) -> dict:
    m = _read_manifest(d)
    files = session_files(d, manifest=True)
    types = set(m.get("types") or [])
    mtime_ms = int(os.path.getmtime(d) * 1000) if os.path.exists(d) else 0
    # t_start: a schema-2 manifest (before the unit suffixes); a manifest
    # without one starts when its directory was last written
    t_start_ms = m.get("t_start_ms") or int(m.get("t_start", 0) * 1000) or mtime_ms
    by_name = {f["name"] for f in files}
    thumb_sidecars: set[str] = set()
    first_video_thumb = None
    for f in files:
        n = f["name"]
        if f["kind"] == "video":
            if n[:3] == "cam" and n[3:4].isdigit():
                types.add("video" + n[3])
            cand = n[:-4] + ".jpg"
            if cand in by_name:
                f["thumb"] = cand
                thumb_sidecars.add(cand)
                if first_video_thumb is None:
                    first_video_thumb = cand
        elif n == "audio.wav":
            types.add("audio")
        elif f["kind"] == "imu" and n[:3] == "imu" and n[3:4].isdigit():
            types.add(n.split(".")[0])
        elif n == "tof.rgtof":
            types.add("tof")

    if "thumb.jpg" in by_name:
        thumb_sidecars.add("thumb.jpg")

    thumb = "thumb.jpg" if "thumb.jpg" in by_name else first_video_thumb
    for f in files:
        if f["kind"] != "image":
            continue
        n = f["name"]
        if n in thumb_sidecars:
            f["role"] = "thumb"
            if thumb is None:
                thumb = n
            continue
        if "thumb.jpg" in by_name:
            f["thumb"] = "thumb.jpg"
        if thumb is None:
            thumb = n
        if n[:3] == "cam" and n[3:4].isdigit() and ("video" + n[3]) not in types:
            types.add("photo" + n[3])
    if m.get("audio_mode") == "mp4" and "audio" in m.get("types", []):
        types.add("audio")               # inside the MP4s: no file of its own
    return {
        "id": rid,
        "dir": d,
        "state": m.get("state", "unknown"),
        "t_start_ms": t_start_ms,
        "duration_s": m.get("elapsed_s", m.get("duration_s", 0)),
        "segment_s": m.get("segment_s", 0),
        "boot_seq": m.get("boot_seq", 0),
        "types": sorted(types, key=lambda t: TYPE_ORDER.index(t) if t in TYPE_ORDER else 9),
        "cams": sorted({int(f["name"][3]) for f in files
                        if f["kind"] in ("video", "image") and f["name"][:3] == "cam"
                        and f["name"][3:4].isdigit()}),
        "files": files,
        "segments": len([f for f in files if f["kind"] == "video"]),
        "size": _dir_size(d),
        "mtime_ms": mtime_ms,
        **({"thumb": thumb} if thumb else {}),
        **({"error": m["error"]} if m.get("error") else {}),
        **({"reason": m["reason"]} if m.get("reason") else {}),
        **({"audio_mics": list(m["audio_mics"])} if isinstance(m.get("audio_mics"), list) else {}),
        **({"audio_gain_db": m["audio_gain_db"]} if isinstance(m.get("audio_gain_db"), int) else {}),
    }


def _scan_all() -> dict:
    items = []
    now = time.time()
    if os.path.isdir(REC_ROOT):
        for e in os.scandir(REC_ROOT):
            if e.is_dir(follow_symlinks=False) and _valid_id(e.name):
                it = _list_one(e.name, now)
                if it:
                    items.append(it)
    # newest first: sessions named by wall-clock time (recordings, photos)
    # by that time; never-synced ids (_b<seq>-<up>s) by boot_seq then uptime,
    # after those
    def order(it):
        if it["id"].startswith("_b"):
            return (0, it.get("boot_seq", 0), it.get("t_start_ms", 0), it["id"])
        return (1, it.get("t_start_ms", 0), it.get("boot_seq", 0), it["id"])

    items.sort(key=order, reverse=True)
    used = sum(it["size"] for it in items)
    return {"recordings": items, "used_bytes": used}


def _refresh():
    try:
        data = _scan_all()
        with _LIST["lock"]:
            _LIST["data"] = data
    except Exception:
        pass                      # keep serving the previous result
    finally:
        _LIST["busy"] = False


def list_recordings(max_age_s: float = 2.0, limit: int | None = None,
                    offset: int = 0) -> dict:
    """One page of the previous result, refreshed in the background; the
    first call after a daemon start and every call after a session or track
    event scans synchronously."""
    now = time.time()
    with _LIST["lock"]:
        data = _LIST["data"]
        dirty = _LIST["dirty"]
        _LIST["dirty"] = False
        stale = now - _LIST["at"] >= max_age_s
        # a dirty call scans here and now; the background refresh is for the rest
        start = stale and not dirty and not _LIST["busy"] and data is not None
        if stale or dirty:
            _LIST["at"] = now
        if start:
            _LIST["busy"] = True
    if data is None or dirty:
        data = _scan_all()
        with _LIST["lock"]:
            _LIST["data"] = data
    elif start:
        try:
            threading.Thread(target=_refresh, daemon=True).start()
        except RuntimeError:      # no thread to be had: the next call asks again
            with _LIST["lock"]:
                _LIST["busy"] = False
    return page(data, limit, offset)


# the list-page convention (same in audiod): a page carries count = items
# in it, total = everything, more = a next page exists
LIST_PAGE_DEFAULT = 50
LIST_PAGE_MAX = 500


def page(data: dict, limit: int | None, offset: int) -> dict:
    items = data["recordings"]
    total = len(items)
    if limit is None or limit < 1:
        limit = LIST_PAGE_DEFAULT
    limit = min(int(limit), LIST_PAGE_MAX)
    offset = max(0, int(offset))
    part = items[offset:offset + limit]
    return {"recordings": part, "count": len(part), "total": total,
            "limit": limit, "offset": offset, "more": offset + len(part) < total}


def page_args(args: dict) -> tuple[int | None, int]:
    """(limit, offset) from call args; raises ValueError on a non-int."""
    limit, offset = args.get("limit"), args.get("offset", 0)
    for v in (limit, offset):
        if v is not None and (isinstance(v, bool) or not isinstance(v, int)):
            raise ValueError("limit and offset must be integers")
    return limit, int(offset or 0)


def get_recording(rid: str) -> dict:
    it = _list_one(rid, time.time())
    return it if it else {"error": "E_NOENT", "message": "no such recording"}


def delete_recording(rid: str) -> tuple[int, dict]:
    gone = {"error": "E_NOENT", "message": "no such recording"}
    with _DEL_LOCK:
        d = _session_dir(rid)
        if not d:
            return 404, gone
        _CACHE.pop(rid, None)
        m = _read_manifest(d)
        if m.get("state") in ("recording", "starting"):
            return 409, {"error": "E_STATE", "message": "recording in progress — stop it first"}
        try:
            shutil.rmtree(d)
        except FileNotFoundError:
            return 404, gone
        except OSError as e:
            return 500, {"error": "E_INTERNAL", "message": str(e)}
    with _LIST["lock"]:
        cur = _LIST["data"]
        if cur:
            keep = [e for e in cur["recordings"] if e["id"] != rid]
            _LIST["data"] = {"recordings": keep,
                             "used_bytes": sum(e["size"] for e in keep)}
        _LIST["at"] = 0.0           # sizes/free space refresh on the next call
    return 200, {"ok": True, "id": rid}


def resolve_file(rid: str, name: str):
    """→ (status, ctype, abs_path, download_name) for httpd._send_file.
    Path traversal is impossible: both parts are whitelisted by regex and
    the file must sit directly inside the session dir."""
    d = _session_dir(rid)
    if not d:
        return 404, "application/json", "", ""
    if not _FILE_RE.match(name or ""):
        return 404, "application/json", "", ""
    path = os.path.join(d, name)
    if not os.path.isfile(path) or os.path.islink(path):
        return 404, "application/json", "", ""
    ctype = _CTYPE[name.rsplit(".", 1)[-1]]
    return 200, ctype, path, f"{rid}-{name}"


def storage() -> dict:
    """The recording volume: total, free, what the sessions hold and the
    floors capture.start refuses / active capture stops below."""
    total_mb, free_mb = _space()
    with _LIST["lock"]:
        used = (_LIST["data"] or {}).get("used_bytes", 0)
    return {"total_mb": total_mb, "free_mb": free_mb, "used_bytes": used,
            "reserve_mb": reserve_mb(), "stop_mb": stop_mb()}


def purge_recordings(older_than_s: int | None = None,
                     keep_free_mb: int | None = None,
                     all_closed: bool = False) -> dict:
    """Delete closed/interrupted sessions oldest-first; active sessions are
    never touched. At least one criterion must be given."""
    now = time.time()
    deleted: list[str] = []
    freed = 0
    if not os.path.isdir(REC_ROOT):
        return {"ok": True, "deleted": [], "count": 0, "freed_bytes": 0,
                "free_mb": _space()[1]}
    cand = []
    for e in os.scandir(REC_ROOT):
        if not e.is_dir(follow_symlinks=False) or not _valid_id(e.name):
            continue
        m = _read_manifest(e.path)
        if m.get("state") in ("recording", "starting"):
            continue
        try:
            mt = e.stat(follow_symlinks=False).st_mtime
        except OSError:
            continue
        cand.append((mt, e.name, e.path))
    cand.sort(key=lambda x: x[0])
    for mt, rid, path in cand:
        if keep_free_mb is not None and _space()[1] >= keep_free_mb and not all_closed and older_than_s is None:
            break
        match = all_closed
        if older_than_s is not None and (now - mt) >= older_than_s:
            match = True
        if keep_free_mb is not None and _space()[1] < keep_free_mb:
            match = True
        if not match:
            continue
        sz = _dir_size(path)
        st, _ = delete_recording(rid)
        if st == 200:
            deleted.append(rid)
            freed += sz
    return {"ok": True, "deleted": deleted, "count": len(deleted),
            "freed_bytes": freed, "free_mb": _space()[1]}


# ── session export: streamed ZIP (store method, no compression) ──────
# Nothing is held: the archive never touches disk, and RAM stays at
# ~2 × 64 KiB regardless of session size. zipfile writes into a small
# sink object whose write() only appends to a deque; the generator
# drains that deque chunk by chunk as the HTTP layer sends. MP4 does
# not compress, so ZIP_STORED costs nothing but the CRC32 (which
# zipfile computes while copying).

import collections
import zipfile

_ZIP_CHUNK = 65536


class _Sink:
    """Write-only target for zipfile; bounded by the consumer's pace."""
    def __init__(self):
        self.q = collections.deque()
        self.buf = bytearray()

    def write(self, b) -> int:
        self.buf += b
        if len(self.buf) >= _ZIP_CHUNK:
            self.q.append(bytes(self.buf))
            self.buf.clear()
        return len(b)

    def flush(self):
        pass

    def drain(self):
        while self.q:
            yield self.q.popleft()


def _zip_chunks(paths, names, mtime, extra=()):
    sink = _Sink()
    with zipfile.ZipFile(sink, "w", compression=zipfile.ZIP_STORED,
                         allowZip64=True) as z:
        for path, name in zip(paths, names):
            zi = zipfile.ZipInfo(name, date_time=mtime)
            zi.compress_type = zipfile.ZIP_STORED
            with open(path, "rb") as f, z.open(zi, "w", force_zip64=True) as dst:
                while True:
                    chunk = f.read(_ZIP_CHUNK)
                    if not chunk:
                        break
                    dst.write(chunk)
                    yield from sink.drain()
        for name, data in extra:          # generated in memory by the caller
            zi = zipfile.ZipInfo(name, date_time=mtime)
            zi.compress_type = zipfile.ZIP_STORED
            with z.open(zi, "w", force_zip64=True) as dst:
                dst.write(data)
            yield from sink.drain()
    # closing the archive writes the central directory into the sink
    if sink.buf:
        sink.q.append(bytes(sink.buf))
        sink.buf.clear()
    yield from sink.drain()


EXPORT_MAX = 20


def export_sessions(arg: str):
    """→ (status, filename, chunk_generator) or (status, msg, None). `arg`
    is comma-separated session ids: one session is exported flat (its
    files at the archive root), several under one <id>/ directory each."""
    ids = [i for i in (x.strip() for x in arg.split(",")) if i]
    if not ids:
        return 400, "ids required", None
    if len(ids) > EXPORT_MAX:
        return 400, f"at most {EXPORT_MAX} sessions per export", None
    dirs = []
    for rid in ids:
        if rid in dirs:
            return 400, f"duplicate id: {rid}", None
        dirs.append(rid)
        if not _session_dir(rid):
            return 404, f"no such recording: {rid}", None
    flat = len(ids) == 1
    paths, names, newest = [], [], 0
    for rid in ids:
        d = _session_dir(rid)
        fl = session_files(d, manifest=True)   # the manifest travels with the data
        if not fl:
            return 404, f"session has no files: {rid}", None
        paths += [os.path.join(d, f["name"]) for f in fl]
        names += [f["name"] if flat else f"{rid}/{f['name']}" for f in fl]
        newest = max(newest, os.path.getmtime(d))
    mt = time.localtime(newest)[:6]
    if mt[0] < 1980:
        mt = (1980, 1, 1, 0, 0, 0)   # the clock starts at 1970 without an RTC
    return 200, (f"{ids[0]}.zip" if flat else "regoggles-sessions.zip"), \
        _zip_chunks(paths, names, mt)
