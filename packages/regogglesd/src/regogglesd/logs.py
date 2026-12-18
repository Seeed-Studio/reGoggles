"""Device logs for the API (gateway-owned object `regoggles.log`).

Only the fixed set below is ever read — `name` is a key into this table,
never a path. `dmesg` is virtual: the kernel ring buffer, read on demand.
The support bundle (`bundle()`) zips them with a device summary that the
caller supplies (it needs the bus).
"""
from __future__ import annotations

import os
import subprocess
import time

from . import files

# (name, path) — absent files are simply not listed
LOGS = (
    ("sysd", "/tmp/regoggles-sysd.log"),
    ("regogglesd", "/tmp/regogglesd.log"),
    ("camerad", "/tmp/regoggles-camerad.log"),
    ("audiod", "/tmp/regoggles-audiod.log"),
    ("otad", "/tmp/regoggles-otad.log"),
    ("sensord", "/tmp/regoggles-sensord.log"),
    ("tofd", "/tmp/regoggles-tofd.log"),
    ("inputd", "/tmp/regoggles-inputd.log"),
    ("media-pipeline", "/mnt/UDISK/media-pipeline.log"),
    ("crash", "/mnt/UDISK/regoggles-crash.log"),
    ("thermal", "/mnt/UDISK/regoggles-thermal.log"),
    ("boots", "/mnt/UDISK/regoggles-boots.log"),
    ("boot-dmesg", "/mnt/UDISK/boot-dmesg.txt"),
    ("ap", "/tmp/ap.log"),
    ("dmesg", None),
)

TAIL_BYTES = 256 * 1024          # never read more than this of one log
TAIL_LINES_DEFAULT = 100
TAIL_LINES_MAX = 1000
BUNDLE_TAIL_BYTES = 4 * 1024 * 1024   # a bigger log ships as its tail


def _paths() -> dict[str, str]:
    return {name: path for name, path in LOGS}


def listing() -> dict:
    rows = []
    for name, path in LOGS:
        if path is None:
            rows.append({"name": name, "virtual": True})
            continue
        try:
            st = os.stat(path)
        except OSError:
            continue
        if st.st_size == 0:
            continue
        rows.append({"name": name, "bytes": st.st_size,
                     "mtime_ms": int(st.st_mtime * 1000)})
    return {"logs": rows, "count": len(rows)}


def _tail_lines(path: str, lines: int) -> list[str]:
    with open(path, "rb") as f:
        size = os.fstat(f.fileno()).st_size
        f.seek(max(0, size - TAIL_BYTES))
        raw = f.read(TAIL_BYTES)
    text = raw.decode(errors="replace")
    out = text.splitlines()
    if size > TAIL_BYTES and out:
        out = out[1:]             # the first line is cut mid-line
    return out[-lines:]


def tail(name: str, lines: int | None = None) -> dict:
    path = _paths().get(name, "")
    n = TAIL_LINES_DEFAULT if lines is None else max(1, min(int(lines), TAIL_LINES_MAX))
    if name == "dmesg":
        p = subprocess.run(["dmesg"], capture_output=True, timeout=10)
        out = p.stdout.decode(errors="replace").splitlines()[-n:]
    elif path:
        if not os.path.isfile(path):
            raise KeyError(name)
        out = _tail_lines(path, n)
    else:
        raise KeyError(name)
    return {"name": name, "lines": out, "count": len(out)}


def bundle(extra: list[tuple[str, bytes]]):
    """→ (status, filename, chunk generator). `extra` = [(arcname, bytes)]
    the caller generated (device summary, ...)."""
    paths, names = [], []
    big = []
    for _name, path in LOGS:
        if not path or not os.path.isfile(path) or os.path.getsize(path) == 0:
            continue
        if os.path.getsize(path) > BUNDLE_TAIL_BYTES:
            with open(path, "rb") as f:
                f.seek(-BUNDLE_TAIL_BYTES, os.SEEK_END)
                big.append((os.path.basename(path) + ".tail", f.read(BUNDLE_TAIL_BYTES)))
            continue
        paths.append(path)
        names.append(os.path.basename(path))
    now = time.localtime()
    mt = now[:6]                       # what ZipInfo takes
    if mt[0] < 1980:                   # the clock starts at 1970 without an RTC
        mt = (1980, 1, 1, 0, 0, 0)
    # (status, content type, download name, chunk generator): the
    # httpd chunk-route shape
    return (200, "application/zip",
            "regoggles-logs-%s.zip" % time.strftime("%Y%m%d-%H%M%S", now),
            files._zip_chunks(paths, names, mt, extra + big))
