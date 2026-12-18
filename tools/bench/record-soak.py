#!/usr/bin/env python3
"""Long-record + large-file bench against the real glasses.

Runs on a host that reaches the glasses over HTTP (the jump host); with
--adb it also reads device-side truth (RSS, VENC/VI counters, md5):

  python3 record-soak.py --host 192.168.9.1 [--duration 600 --segment 60]
                         [--cams 0,1] [--bitrate 8000000] [--export] [--adb SERIAL]

Record  the given cams at 2000x1488@30 through the real API (streams on, then
        capture.start with a timed stop). Samples elapsed, sealed
        segments, bytes, free MB, pipeline RSS, VENC fps/drops and VI frame
        loss. Checks: timed stop, segment cadence and size spread, flat
        RSS, zero drops/loss, manifest == directory, streams resumed.
Export  streams the session zip to disk (never RAM) while sampling the
        daemon's RSS: full CRC pass, members and sizes == device listing.
Timing   every segment's sample table (read through Range requests, no
        download): frame count, duration and the largest gap between two
        consecutive frames. A hole at a rotation means the capture loop
        was blocked; encoder drop counters do not see that class of loss.
Range   the largest segment as four 206 ranges and as an aborted stream
        resumed at its byte offset: md5 == the device's own md5sum.
Stdlib only. Exit code 0 iff every check passed.
"""
import argparse
import hashlib
import http.client
import json
import os
import re
import struct
import subprocess
import sys
import time
import traceback
import urllib.parse
import zipfile

RESULTS = []
ADB = ""


def check(name, ok, detail=""):
    RESULTS.append((name, bool(ok), str(detail)[:160]))
    print("%s %-58s %s" % ("PASS" if ok else "FAIL", name,
                           str(detail)[:160]), flush=True)


def info(msg):
    print("     " + msg, flush=True)


def fmt(b):
    b = float(b)
    return "%.2f GB" % (b / 1e9) if b >= 1e9 else "%.1f MB" % (b / 1e6)


class Dev:
    def __init__(self, host):
        self.host = host
        self.tok = ""

    def conn(self, timeout=60):
        return http.client.HTTPConnection(self.host, 80, timeout=timeout)

    def req(self, method, path, body=None, auth=True, headers=None,
            timeout=60):
        c = self.conn(timeout)
        h = dict(headers or {})
        if auth:
            h["Authorization"] = "Bearer " + self.tok
        data = None
        if body is not None:
            data = json.dumps(body).encode()
            h["Content-Type"] = "application/json"
        try:
            c.request(method, path, body=data, headers=h)
            r = c.getresponse()
            raw = r.read()
            return r.status, {k.lower(): v for k, v in r.getheaders()}, raw
        finally:
            c.close()

    def login(self, user, pw):
        st, _, raw = self.req("POST", "/v1/call",
                              {"object": "regoggles.auth", "method": "auth.login",
                               "args": {"user": user, "password": pw}}, auth=False)
        tok = ((json.loads(raw).get("result") or {}).get("token") if st == 200 else None)
        if not tok:
            raise SystemExit("login failed: %s %s" % (st, raw[:200]))
        self.tok = tok

    def call(self, obj, method, args=None):
        for attempt in range(6):
            st, _, raw = self.req("POST", "/v1/call", {
                "object": "regoggles." + obj, "method": method,
                "args": args or {}})
            if st != 503:
                break
            time.sleep(0.5)       # E_BUSY: the console has its own pollers
        j = json.loads(raw)
        if st != 200:
            raise RuntimeError("%s.%s -> %s %s" % (obj, method, st, raw[:200]))
        return j.get("result", j)

    def get(self, path):
        st, _, raw = self.req("GET", path)
        if st != 200:
            raise RuntimeError("GET %s -> %s %s" % (path, st, raw[:200]))
        return json.loads(raw)


def dev_sh(cmd, timeout=40):
    if not ADB:
        return ""
    p = subprocess.run(["adb", "-s", ADB, "shell", cmd], capture_output=True,
                       text=True, timeout=timeout)
    return (p.stdout or "").replace("\r", "")


def dev_probe():
    """Device-side counters: pipeline RSS, VENC fps/drops, VI frame loss."""
    if not ADB:
        return None
    out = dev_sh("for p in $(pidof media-pipeline); do grep VmRSS "
                 "/proc/$p/status; done; echo ==VE; cat "
                 "/sys/kernel/debug/mpp/ve_base; echo ==VI; cat "
                 "/sys/kernel/debug/mpp/vi")
    rss = sum(int(x) for x in re.findall(r"VmRSS:\s+(\d+) kB", out))
    ve = out.split("==VE", 1)[-1].split("==VI", 1)[0]
    vi = out.split("==VI", 1)[-1]
    venc = []
    for blk in re.split(r"\*+Ch\[", ve)[1:]:
        if "BaseInfo" not in blk:
            continue
        g = lambda pat: (re.search(pat, blk) or [None, "0"])[1]
        venc.append({
            "ch": int(re.match(r"(\d+)", blk).group(1)),
            "fps": float(g(r"FrameRate\(fps\): Avg:([\d.]+)")),     # lifetime average
            "fps_now": float(g(r"FrameRate\(fps\): Avg:[\d.]+ Act:([\d.]+)")),
            "kbps": int(g(r"BitRate\(Kbps\): Avg:(\d+)")),
            "drop": int(g(r"Drop: total: (\d+)")),
            "odrop": int(g(r"onlineDropNum: (\d+)")),
        })
    vis = {}
    for m in re.finditer(r"^vi(\d+):(.*?)\*{10,}", vi, re.S):
        f = re.search(r"frame => cnt: (\d+), lost_cnt: (\d+), error_cnt: (\d+)",
                      m.group(2))
        if f and int(f.group(1)):
            vis[int(m.group(1))] = tuple(int(x) for x in f.groups())
    return {"rss_kb": rss, "venc": venc, "vi": vis}


def daemon_rss():
    if not ADB:
        return -1
    out = dev_sh("for p in $(pidof python3); do grep VmRSS /proc/$p/status; "
                 "done")
    return sum(int(x) for x in re.findall(r"VmRSS:\s+(\d+) kB", out))


def stream_to(dev, path, out_path, label, sample=None, every=10.0):
    """GET `path` streamed to `out_path` in 256 KiB reads. -> (bytes, secs)"""
    c = dev.conn(timeout=120)
    c.request("GET", path, headers={"Authorization": "Bearer " + dev.tok})
    r = c.getresponse()
    if r.status != 200:
        c.close()
        raise RuntimeError("%s -> HTTP %s" % (path, r.status))
    n, t0, last = 0, time.time(), time.time()
    with open(out_path, "wb") as f:
        while True:
            b = r.read(256 * 1024)
            if not b:
                break
            f.write(b)
            n += len(b)
            if time.time() - last >= every:
                info("%s %s  %.2f MB/s" % (label, fmt(n), n / 1e6 /
                                           (time.time() - t0)))
                if sample:
                    sample()
                last = time.time()
    c.close()
    return n, time.time() - t0


def fetch_range(dev, path, rng, md5):
    """One Range request; body appended to `tmp` and fed into `md5`.
    -> (status, content-range, bytes)"""
    c = dev.conn(timeout=120)
    h = {"Authorization": "Bearer " + dev.tok}
    if rng:
        h["Range"] = rng
    c.request("GET", path, headers=h)
    r = c.getresponse()
    cr = r.getheader("Content-Range")
    n = 0
    with open(TMP, "ab") as f:
        while True:
            b = r.read(256 * 1024)
            if not b:
                break
            f.write(b)
            md5.update(b)
            n += len(b)
    c.close()
    return r.status, cr, n


def ranged_body(dev, path, start, end):
    """Bytes start..end of a download route (206)."""
    c = dev.conn(timeout=120)
    c.request("GET", path, headers={"Authorization": "Bearer " + dev.tok,
                                    "Range": "bytes=%d-%d" % (start, end)})
    r = c.getresponse()
    body = r.read()
    c.close()
    if r.status != 206:
        raise RuntimeError("range %d-%d -> HTTP %s" % (start, end, r.status))
    return body


_CONTAINERS = {b"moov", b"trak", b"mdia", b"minf", b"stbl", b"edts"}


def _boxes(buf, pos, end):
    while pos + 8 <= end:
        size, typ = struct.unpack(">I4s", buf[pos:pos + 8])
        hdr = 8
        if size == 1:
            size = struct.unpack(">Q", buf[pos + 8:pos + 16])[0]
            hdr = 16
        elif size == 0:
            size = end - pos
        yield typ, pos + hdr, min(pos + size, end)
        pos += size


def mp4_timing(dev, rid, name, size):
    """Frame timing straight from the MP4 sample table, read through Range
    requests. This muxer writes a fast-start layout (ftyp, moov, free,
    mdat); the moov-at-the-end layout is handled too.
    -> dict(frames, duration_s, max_gap_ms, nominal_ms, gaps)
    """
    path = "/v1/files/download?" + urllib.parse.urlencode({"id": rid, "name": name})
    head_n = min(size, 64 * 1024)
    tail_n = min(size, 2 * 1024 * 1024)
    head = ranged_body(dev, path, 0, head_n - 1)
    buf = None
    pos = 0
    while pos + 8 <= len(head):            # top-level walk
        bsize, typ = struct.unpack(">I4s", head[pos:pos + 8])
        if bsize == 1:
            bsize = struct.unpack(">Q", head[pos + 8:pos + 16])[0]
        elif bsize == 0:
            bsize = size - pos
        if typ == b"moov":
            if pos + bsize > len(head):    # long segment: bigger table
                head += ranged_body(dev, path, head_n, pos + bsize - 1)
            buf, off = head, pos
            break
        pos += bsize
    if buf is None:                        # moov after mdat, at the end
        tail = ranged_body(dev, path, size - tail_n, size - 1)
        off = pos - (size - tail_n)
        if off < 0 or tail[off + 4:off + 8] != b"moov":
            raise RuntimeError("no moov box at either end of the file")
        buf = tail

    def leaf(tag, b0, b1):
        """(payload start, payload end) of the first box `tag` in buf[b0:b1)"""
        for t, x0, x1 in _boxes(buf, b0, b1):
            if t == tag:
                return x0, x1
        return None

    timescale = duration = None
    stts = None
    for t, b0, b1 in _boxes(buf, off, len(buf)):
        if t != b"moov":
            continue
        mv = leaf(b"mvhd", b0, b1)
        if mv:
            v = buf[mv[0]]
            if v == 1:
                timescale = struct.unpack(">I", buf[mv[0] + 20:mv[0] + 24])[0]
                duration = struct.unpack(">Q", buf[mv[0] + 24:mv[0] + 32])[0]
            else:
                timescale = struct.unpack(">I", buf[mv[0] + 12:mv[0] + 16])[0]
                duration = struct.unpack(">I", buf[mv[0] + 16:mv[0] + 20])[0]
        for t2, c0, c1 in _boxes(buf, b0, b1):
            if t2 != b"trak":
                continue
            md = leaf(b"mdia", c0, c1)
            mn = leaf(b"minf", *md) if md else None
            sb = leaf(b"stbl", *mn) if mn else None
            st = leaf(b"stts", *sb) if sb else None
            if st:
                stts = buf[st[0]:st[1]]
    if not timescale or stts is None:
        raise RuntimeError("no mvhd/stts in moov")
    n = struct.unpack(">I", stts[4:8])[0]
    deltas = []
    for i in range(n):
        cnt, delta = struct.unpack(">II", stts[8 + 8 * i:16 + 8 * i])
        deltas += [delta] * cnt
    if not deltas:
        raise RuntimeError("empty stts")
    body = sorted(deltas[1:]) or deltas
    nominal = body[len(body) // 2]
    gaps = [d for d in deltas[1:] if d > 2.5 * nominal]      # >= 3 frames lost
    minor = [d for d in deltas[1:] if 1.6 * nominal < d <= 2.5 * nominal]
    return {"frames": len(deltas), "duration_s": duration / float(timescale),
            "max_gap_ms": 1000.0 * max(deltas[1:] or deltas) / timescale,
            "nominal_ms": 1000.0 * nominal / timescale,
            "gaps": ["%.0f ms" % (1000.0 * g / timescale) for g in gaps],
            "minor": ["%.0f ms" % (1000.0 * g / timescale) for g in minor]}


def fetch_head(dev, path):
    c = dev.conn(timeout=30)
    c.request("HEAD", path, headers={"Authorization": "Bearer " + dev.tok})
    r = c.getresponse()
    h = {k.lower(): v for k, v in r.getheaders()}
    r.read()
    c.close()
    return r.status, h


TMP = ""


def record_phase(a, dev):
    """Streams on, timed session, sampled. -> (id, dir, files, bytes, manifest)"""
    main_res = {"w": a.w, "h": a.h, "fps": a.fps, "bitrate": a.bitrate}
    for i in a.cams:
        dev.call("camera", "camera.stream.start", {
            "cam": i, "name": "ch%d" % i, "main": main_res, "sinks": ["rtsp"]})
        time.sleep(2)
    time.sleep(a.settle)      # let bring-up settle: a restart inside the
    r = dev.call("capture", "capture.start", {     # accepted at once; first seconds can wedge VI
        "types": ["video%d" % i for i in a.cams],
        "segment_s": a.segment, "duration_s": a.duration})
    rid, rdir = r["id"], r["dir"]
    info("session %s -> %s" % (rid, rdir))
    check("record: id is a wall-clock name", re.match(r"^\d{8}-\d{6}$", rid), rid)

    def entry():
        for e in dev.call("files", "files.list").get("recordings", []):
            if e["id"] == rid:
                return e
        return {}

    first = last = None
    samples, min_fps, prev_bytes, stalls = 0, 99.0, 0, 0
    min_now = 99.0
    t_start, elapsed = time.time(), 0
    while True:
        time.sleep(a.sample)
        c = dev.call("capture", "capture.status")
        e = entry()
        p = dev_probe() or {"rss_kb": -1, "venc": [], "vi": {}}
        el = c.get("elapsed_s")
        if not c.get("active") or c.get("id") != rid or el is None:
            break
        elapsed, samples = el, samples + 1
        live = [v for v in p["venc"] if v["ch"] in a.cams and v["kbps"] > 0]
        fps = [v["fps"] for v in live]
        if fps:
            min_fps = min(min_fps, min(fps))
            min_now = min(min_now, min(v["fps_now"] for v in live))
        if samples > 2 and e.get("size", 0) <= prev_bytes:
            stalls += 1
        prev_bytes = e.get("size", 0)
        if first is None:
            first = p
        last = p
        info("t=%4ds elapsed=%4ds segs=%d bytes=%s free=%sMB rss=%.1fMB "
             "venc avg=%s now=%s kbps=%s drop=%s/%s vi_lost=%s" % (
                 time.time() - t_start, el,
                 sum(1 for f in e.get("files", []) if f["name"].endswith(".mp4")),
                 fmt(e.get("size", 0)), dev.call("files", "files.storage").get("free_mb", "?"),
                 p["rss_kb"] / 1024.0, fps, [v["fps_now"] for v in live],
                 [v["kbps"] for v in live],
                 [v["drop"] for v in live], [v["odrop"] for v in live],
                 [v[1] for v in p["vi"].values()]))
    for _ in range(20):          # the manifest follows the sealed process
        e = entry()
        if e.get("state") != "recording":
            break
        time.sleep(1)

    print("\n== record checks ==")
    check("record: timed stop honored", e.get("state") == "closed", e.get("state"))
    dur = e.get("duration_s", 0)
    # the timer starts with the first video on disk: a cold camera adds
    # its bring-up in front, the seal a second or two behind
    check("record: duration == requested (+0..20 s)",
          a.duration <= dur <= a.duration + 20, "%ds of %ds" % (dur, a.duration))
    files = e.get("files", [])
    check("record: no .part left behind",
          not any(f["name"].endswith(".part") for f in files),
          [f["name"] for f in files if f["name"].endswith(".part")])
    want = max(1, round(a.duration / float(a.segment)))
    for c in a.cams:
        seg = [f["size"] for f in files if f["kind"] == "video" and f["name"].startswith("cam%d-" % c)]
        n = len(seg)
        check("record: cam%d segment count (%ds segments -> %d)" % (c, a.segment, want),
              abs(n - want) <= 1, n)
        if n >= 4:
            body = sorted(seg)[1:-1]
            mean = sum(body) / float(len(body))
            spread = (max(body) - min(body)) / mean if mean else 9
            check("record: cam%d segment sizes even (spread %.0f%%)" % (c, spread * 100),
                  spread < 0.6, "%s .. %s" % (fmt(min(body)), fmt(max(body))))
    # frame timing from the sample tables: a hole right after a rotation
    # means the capture loop was blocked (thumbnail grab, slow seal)
    for c in a.cams:
        seg = sorted((f for f in files if f["kind"] == "video" and f["name"].startswith("cam%d-" % c)),
                     key=lambda f: f["name"])
        worst, frames, holes, short = 0.0, [], [], []
        for k, f in enumerate(seg):
            try:
                tm = mp4_timing(dev, rid, f["name"], f["size"])
            except Exception as ex:
                check("record: cam%d segment %d sample table readable" % (c, k), False, repr(ex)[:80])
                continue
            worst = max(worst, tm["max_gap_ms"])
            frames.append(tm["frames"])
            holes += ["%s:%s" % (f["name"][-7:-4], g) for g in tm["gaps"]]
            if tm["minor"]:
                info("%s: single-frame hiccups %s (startup jitter is tolerable, holes are not)" % (f["name"], tm["minor"]))
            # the cut waits for the first IDR at/after segment_s: one GOP
            # (plus the encoder's paired IDR) of slack is by design
            want = a.segment * a.fps
            if k < len(seg) - 1 and not want - 3 <= tm["frames"] <= want + 36:
                short.append("%s=%d (want %d..%d)" % (f["name"][-7:-4], tm["frames"], want - 3, want + 36))
        check("record: cam%d no hole between consecutive frames (worst %.0f ms, nominal %.1f)" % (c, worst, tm["nominal_ms"]),
              not holes, holes[:6])
        check("record: cam%d full segments hold segment_s x fps frames (+1 GOP)" % c, not short, short or frames)
    total = sum(f["size"] for f in files)
    nominal = len(a.cams) * a.bitrate // 8 * a.duration
    check("record: bytes within 0.2x..1.6x of nominal %s" % fmt(nominal),
          0.2 * nominal <= total <= 1.6 * nominal, fmt(total))
    man = dev_sh("cat %s/session.json" % rdir)
    mt = re.search(r'"total_bytes": (\d+)', man)
    check("record: manifest total_bytes == directory",
          bool(mt) and int(mt.group(1)) == total,
          "%s vs %s" % (mt.group(1) if mt else "?", total))
    check("record: no growth stall between samples", stalls == 0, stalls)
    if first and last and first.get("rss_kb") > 0:
        growth = (last["rss_kb"] - first["rss_kb"]) / 1024.0
        check("record: pipeline RSS flat (%+.1f MB over %ds)" % (growth, dur),
              abs(growth) < 4.0, "%.1f -> %.1f MB" % (first["rss_kb"] / 1024.0,
                                                     last["rss_kb"] / 1024.0))
        drops = sum(v["drop"] + v["odrop"] for v in last["venc"]
                    if v["ch"] in a.cams)
        check("record: VENC dropped no frames", drops == 0,
              [(v["ch"], v["drop"], v["odrop"]) for v in last["venc"]])
        lost = sum(v[1] + v[2] for v in last["vi"].values())
        check("record: VI lost no frames", lost == 0, last["vi"])
        # the instantaneous rate dips while a segment is sealed and the next
        # one is opened (every segment_s); the lifetime average is the truth
        info("instantaneous encoder rate dipped to %.0f fps (segment rotation)" % min_now)
        check("record: VENC average fps (min %.1f)" % min_fps,
              min_fps >= a.fps - 0.5, min_fps)
    else:
        info("(no --adb: RSS / VENC / VI counters not sampled)")
    st = dev.call("camera", "camera.status")
    act = [c["active"] for c in st.get("cams", []) if c["id"] in a.cams]
    check("record: streams resumed after the session",
          st.get("running") and all(act), act)
    return rid, rdir, files, total, man


def export_phase(a, dev, rid, rdir, files, total, man, base):
    print("\n== export ==")
    q = urllib.parse.urlencode({"ids": rid})
    out = os.path.join(a.out, rid + ".zip")
    if os.path.exists(out):
        os.remove(out)
    peak = [base]

    def rss_sample():
        r_ = daemon_rss()
        if r_ > peak[0]:
            peak[0] = r_

    n, secs = stream_to(dev, "/v1/files/export?" + q, out, "zip", rss_sample)
    info("zip %s in %.0f s = %.2f MB/s" % (fmt(n), secs, n / 1e6 / secs))
    check("export: zip size ~= session bytes (+headers)",
          abs(n - total) < 0.03 * total + 1e6, "%s vs %s" % (fmt(n), fmt(total)))
    with zipfile.ZipFile(out) as z:
        names = {i.filename: i.file_size for i in z.infolist()}
        have = {f["name"]: f["size"] for f in files}
        check("export: every segment is a member with its size",
              all(names.get(k) == v for k, v in have.items()) and
              len(names) == len(have) + 1, "%d members" % len(names))
        if man and "session.json" in names:
            check("export: manifest == the device copy",
                  z.read("session.json").decode().strip() == man.strip())
        bad = z.testzip()            # full CRC pass over every member
    check("export: full CRC pass", bad is None, bad)
    if base > 0:
        check("export: regogglesd RSS bounded (peak +%d kB)" % (peak[0] - base),
              peak[0] - base < 12000, "%d -> %d kB" % (base, peak[0]))
    if not a.keep_zip and os.path.exists(out):
        os.remove(out)
    else:
        info("zip kept at %s" % out)

    if a.no_range:
        return
    print("\n== range ==")
    big = max(files, key=lambda f: f["size"])
    size = big["size"]
    path = "/v1/files/download?" + urllib.parse.urlencode(
        {"id": rid, "name": big["name"]})
    sth, hh = fetch_head(dev, path)
    check("range: HEAD 200 + Accept-Ranges + Content-Length",
          sth == 200 and hh.get("accept-ranges") == "bytes" and
          int(hh.get("content-length", -1)) == size,
          "%s %s %s" % (sth, hh.get("accept-ranges"), hh.get("content-length")))
    ref = (dev_sh("md5sum %s/%s" % (rdir, big["name"])).split() or [""])[0]
    info("%s: %s, device md5 %s" % (big["name"], fmt(size), ref))

    def fresh():
        if os.path.exists(TMP):
            os.remove(TMP)
        return hashlib.md5()

    md5, ok, got = fresh(), True, 0
    q1, q3 = size // 4, size // 4 * 3
    for s_, e_ in ((0, q1 - 1), (q1, size // 2 - 1), (size // 2, q3 - 1),
                   (q3, size - 1)):
        rs, cr, n = fetch_range(dev, path, "bytes=%d-%d" % (s_, e_), md5)
        ok = ok and rs == 206 and cr == "bytes %d-%d/%d" % (s_, e_, size) \
            and n == e_ - s_ + 1
        got += n
    check("range: four 206 ranges with exact Content-Range and length",
          ok and got == size, "%s of %s" % (got, size))
    check("range: reassembled md5 == device md5sum",
          bool(ref) and md5.hexdigest() == ref, md5.hexdigest())
    # a client that walks away mid-stream and resumes at its byte offset
    md5 = fresh()
    cut = 1000003
    c = dev.conn(timeout=60)
    c.request("GET", path, headers={"Authorization": "Bearer " + dev.tok})
    rr = c.getresponse()
    with open(TMP, "wb") as f:
        b = rr.read(cut)
        f.write(b)
    md5.update(b)
    if c.sock is not None:
        c.sock.close()               # unread data left: the server sees a RST
    c.close()
    time.sleep(1)
    rs, cr, n = fetch_range(dev, path, "bytes=%d-" % cut, md5)
    check("range: resume after abort -> 206 from byte %d" % cut,
          rs == 206 and cr == "bytes %d-%d/%d" % (cut, size - 1, size) and
          cut + n == size, "%s %s" % (rs, cr))
    check("range: resumed copy md5 == device md5sum",
          bool(ref) and md5.hexdigest() == ref, md5.hexdigest())
    rs, cr, n = fetch_range(dev, path, "bytes=%d-" % size, fresh())
    check("range: start past EOF -> 416", rs == 416 and n == 0, "%s %s" % (rs, cr))
    os.remove(TMP)


def run(a, dev):
    print("== preflight ==")
    iv = dev.call("system", "sys.info")
    drift = abs(iv.get("epoch_ms", 0) / 1000.0 - time.time())
    check("device clock within 60 s of host", drift < 60,
          "%.0f s off, clock_valid=%s" % (drift, iv.get("clock_valid")))
    stale = dev.call("capture", "capture.status")
    if stale.get("active"):
        dev.call("capture", "capture.stop", {})
        time.sleep(4)
        check("preflight: no stale recording", False, "stopped a leftover")
    cams = dev.call("camera", "camera.list").get("cameras", [])
    miss = [c["name"] for c in cams if c["id"] in a.cams and not c.get("present")]
    check("preflight: cameras %s present" % a.cams, not miss,
          miss and ("absent: " + ", ".join(miss)) or cams)
    if miss:
        raise RuntimeError("camera(s) not present: %s" % ", ".join(miss))
    free0 = dev.call("files", "files.storage").get("free_mb", 0)
    need_mb = len(a.cams) * a.bitrate // 8 * a.duration // 1000000
    check("preflight: free space", free0 > need_mb + 512,
          "%d MB free, ~%d MB needed" % (free0, need_mb))
    base = daemon_rss()
    if base > 0:
        info("regogglesd RSS baseline %d kB" % base)

    rid, rdir, files, total, man = record_phase(a, dev)
    if a.export:
        export_phase(a, dev, rid, rdir, files, total, man, base)
    return rid, total, free0


def main():
    global ADB, TMP
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--host", default="192.168.9.1")
    ap.add_argument("--user", default="root")
    ap.add_argument("--password", default=os.environ.get("RG_PW", ""))
    ap.add_argument("--duration", type=int, default=600)
    ap.add_argument("--segment", type=int, default=60)
    ap.add_argument("--cams", default="0,1", help="cams to record, e.g. 0 or 0,1")
    ap.add_argument("--bitrate", type=int, default=8000000)
    ap.add_argument("--w", type=int, default=2000)
    ap.add_argument("--h", type=int, default=1488)
    ap.add_argument("--fps", type=int, default=30)
    ap.add_argument("--sample", type=int, default=15, help="sample period s")
    ap.add_argument("--settle", type=int, default=8,
                    help="seconds between stream start and record start")
    ap.add_argument("--export", action="store_true")
    ap.add_argument("--no-range", action="store_true")
    ap.add_argument("--adb", default=os.environ.get("RG_ADB", ""),
                    help="adb serial for device-side truth checks")
    ap.add_argument("--out", default="soak-out", help="download dir (on disk)")
    ap.add_argument("--keep-zip", action="store_true")
    ap.add_argument("--delete", action="store_true",
                    help="delete the session on the device afterwards")
    a = ap.parse_args()
    if not a.password:
        ap.error("set RG_PW to the glasses root password (bench-local, never in the file)")
    a.cams = [int(x) for x in a.cams.split(",") if x != ""]
    ADB = a.adb
    t0 = time.time()
    os.makedirs(a.out, exist_ok=True)
    TMP = os.path.join(a.out, "ranges.bin")
    print("== record-soak %s  %dx%d@%d %d Mbps, %ds / %ds segments ==" % (
        a.host, a.w, a.h, a.fps, a.bitrate // 1000000, a.duration, a.segment))
    dev = Dev(a.host)
    dev.login(a.user, a.password)
    rid, total, free0 = "", 0, 0
    try:
        rid, total, free0 = run(a, dev)
    except Exception as ex:
        check("bench ran to the end", False, repr(ex)[:160])
        traceback.print_exc()
    try:
        dev.call("camera", "camera.stream.stop", {"cam": -1})
        if a.delete and rid:
            dev.call("files", "files.delete", {"id": rid})
            info("session deleted on the device")
        free1 = dev.call("files", "files.storage").get("free_mb", 0)
        info("device free %d MB -> %d MB (session %s)" % (free0, free1,
                                                          fmt(total)))
    except Exception as ex:
        check("cleanup", False, repr(ex)[:160])

    fails = [r for r in RESULTS if not r[1]]
    print("\n=== %d checks, %d passed, %d failed (%.0fs) ===" % (
        len(RESULTS), len(RESULTS) - len(fails), len(fails), time.time() - t0))
    for r in fails:
        print("   FAIL", r[0], "|", r[2])
    return 0 if not fails else 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(130)
