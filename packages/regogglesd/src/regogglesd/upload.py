"""Two-phase OTA over REST — the upload half (phase 1 of 2).

`POST /v1/ota/upload` spools the request body to disk and hashes it as it
arrives (a 44 MB image never sits in RAM on a 62 MB device). It does NOT
install: the explicit confirmation is a separate `ota.install.local` call
with the returned path — upload and install are two operations by design,
with `ota.list.local` as the review step in between.

Spool location: /mnt/UDISK when writable (persistent storage), else /tmp
(tmpfs — RAM; guarded by an upload cap so a huge body cannot OOM the box).
"""
from __future__ import annotations

import hashlib
import itertools
import os
import time
from typing import Iterator

from .httpd import Request

MAX_UPLOAD = 128 << 20  # 128 MiB ceiling (full image ~44 MB)
SPOOL_NAMES = ("/mnt/UDISK", "/tmp")
_spool_seq = itertools.count(1)  # same-second uploads must not overwrite


def _spool_dir() -> str:
    for d in SPOOL_NAMES:
        if os.path.isdir(d) and os.access(d, os.W_OK):
            return d
    return "/tmp"


def make_upload_handler():
    """Streaming route: chunks land in the spool file; sha256 computed
    incrementally; reply identifies the upload for the confirm step.

    On overflow the remaining chunks are drained to the floor so the client
    reliably reads the 413 (bounded by the connection timeout, and the
    generator stops discarding past one extra chunk-batch)."""

    def handler(req: Request, chunks: Iterator[bytes]) -> tuple[int, dict]:
        spool = _spool_dir()
        # seconds + pid + in-process counter: unique even for concurrent
        # same-second uploads (board-observed collision: three pushes in one
        # second shared one spool name and overwrote each other)
        name = f"regoggles-upload-{int(time.time())}-{os.getpid()}-{next(_spool_seq)}.swu"
        path = os.path.join(spool, name)
        digest = hashlib.sha256()
        size = 0
        overflow = False
        try:
            with open(path + ".part", "wb") as f:
                for chunk in chunks:
                    size += len(chunk)
                    if size > MAX_UPLOAD:
                        overflow = True
                        break
                    digest.update(chunk)
                    f.write(chunk)
                f.flush()
                os.fsync(f.fileno())
        except OSError as e:
            _unlink(path + ".part")
            return 500, {"error": "E_INTERNAL", "message": f"spool failed: {e}"}

        if overflow:
            _unlink(path + ".part")
            # drain the DECLARED remainder (the generator is bounded by
            # Content-Length, so this terminates) so the client reliably
            # reads the 413 instead of an RST
            for _ in chunks:
                pass
            return 413, {"error": "E_INVAL",
                         "message": f"upload exceeds {MAX_UPLOAD} bytes"}
        os.rename(path + ".part", path)

        # upload ONLY. The install is a separate, explicit confirmation:
        # POST /v1/call {"object": "regoggles.ota",
        #                "method": "ota.install.local", "args": {"path": ...}}
        return 202, {"path": path, "sha256": digest.hexdigest(), "size": size}

    return handler


def _unlink(path: str) -> None:
    try:
        os.unlink(path)
    except OSError:
        pass


# ── music library upload ──────────────────────────────────────────────
# POST /v1/audio/upload?name=<file.wav>: the body is the WAV file. Stored
# in /mnt/UDISK/music (audiod's library, played with audio.play {name}).
# 16-bit PCM WAV only — audiod refuses anything else at play time, so the
# header is checked here to fail fast.

MUSIC_ROOT = "/mnt/UDISK/music"
MAX_MUSIC = 128 << 20


def valid_music_name(name: str) -> bool:
    if not name or len(name.encode()) > 256 or len(name) > 64:
        return False
    if not name.lower().endswith(".wav") or name in (".", ".."):
        return False
    return not any((ord(c) < 0x20 or ord(c) == 0x7f) or c in "/\\" for c in name)


def make_music_upload_handler():
    def handler(req: Request, chunks: Iterator[bytes]) -> tuple[int, dict]:
        name = req.query.get("name", "")
        if not valid_music_name(name):
            return 400, {"error": "E_INVAL",
                         "message": "name must be a .wav file name (no path)"}
        try:
            os.makedirs(MUSIC_ROOT, 0o755, exist_ok=True)
            path = os.path.join(MUSIC_ROOT, name)
            size = 0
            head = b""
            with open(path + ".part", "wb") as f:
                for chunk in chunks:
                    if len(head) < 12:
                        head += chunk[:12 - len(head)]
                    size += len(chunk)
                    if size > MAX_MUSIC:
                        _unlink(path + ".part")
                        for _ in chunks:
                            pass
                        return 413, {"error": "E_INVAL",
                                     "message": f"upload exceeds {MAX_MUSIC} bytes"}
                    f.write(chunk)
                f.flush()
                os.fsync(f.fileno())
            if len(head) < 12 or head[:4] != b"RIFF" or head[8:12] != b"WAVE":
                _unlink(path + ".part")
                return 400, {"error": "E_INVAL",
                             "message": "not a WAV file (RIFF/WAVE header missing)"}
            os.rename(path + ".part", path)
        except OSError as e:
            return 500, {"error": "E_INTERNAL", "message": f"spool failed: {e}"}
        return 200, {"name": name, "size": size}

    return handler
