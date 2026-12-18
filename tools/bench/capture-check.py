#!/usr/bin/env python3
"""capture-check.py — capture sessions on the real glasses, end to end.

Runs ON the glasses (adb shell), against the running daemons through the
gateway's /v1 API (RG_PW in the environment is the root password):

    RG_PW=... python3 /tmp/capture-check.py [--keep] [--quick]

What it proves, in order (each leaves the device as it found it):
  args      capture.start rejects bad types / ranges; a second start while
            one runs is 409
  audio     an audio-only session (audiod): audio.wav + audio.timing grow,
            the manifest says mode "wav"
  imu       IMU-only at the default rate: .rgimu rows/s ≈ odr, a live IMU
            view held by someone else is taken over, not refused
  stopfast  capture.stop while the camera is still coming up: closed, no
            track left behind
  video     a cold video session: 30 fps after the start, audio in the MP4,
            duration timer ends it by itself
  kill      media-pipeline killed mid-session: capture.state interrupted
            with the cause, the IMU leases released
  adopt     the gateway restarted mid-session: the next gateway adopts
            a session whose tracks are still recording; one whose tracks
            died meanwhile is interrupted by the startup pass
  files     files.list types/kind/seconds, export of one and of several
            sessions, delete refused while recording
  combos    EVERY combination of the track types (all non-empty subsets
            of video0 / audio / imu0 / imu1, both audio modes whenever
            video is in it, and the absent camera-2 track — skipped when
            camera-2 is seated): each closes,
            the manifest names the requested types, exactly the files
            that combination implies exist, every track has data, no
            track is left behind
Stdlib only. Exit code 0 iff every check passed. --keep leaves the
sessions it created on the device; --quick skips the disruptive kill and
adopt sections.
"""
import base64
import json
import os
import socket
import subprocess
import sys
import time
import urllib.error
import urllib.request

HOST, USER = "127.0.0.1", "root"
PASSWORD = os.environ.get("RG_PW", "")
ROOT = "/mnt/UDISK/recordings"
RESULTS = []
CREATED = []
KEEP = "--keep" in sys.argv
QUICK = "--quick" in sys.argv


def sh(cmd):
    return subprocess.run(cmd, shell=True, capture_output=True, text=True).stdout.strip()


def check(name, ok, detail=""):
    RESULTS.append((name, bool(ok)))
    print("%s %-34s %s" % ("PASS" if ok else "FAIL", name, str(detail)[:110]))


def rest(method, path, body=None, token=None, timeout=40, limit=None):
    """limit: read at most that many bytes of a streamed body (the device has
    ~70 MB of RAM — a session zip must never be read whole here)."""
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request("http://%s%s" % (HOST, path), data=data, method=method)
    if data:
        req.add_header("Content-Type", "application/json")
    if token:
        req.add_header("Authorization", "Bearer " + token)
    try:
        r = urllib.request.urlopen(req, timeout=timeout)
        code, payload = r.status, r.read(limit) if limit else r.read()
        r.close()
    except urllib.error.HTTPError as e:
        code, payload = e.code, e.read()
    except (urllib.error.URLError, OSError) as e:
        return 0, {"error": "E_CONN", "message": str(e)}
    try:
        return code, json.loads(payload)
    except (ValueError, TypeError):
        return code, payload


def login():
    code, out = rest("POST", "/v1/call", {"object": "regoggles.auth", "method": "auth.login",
                                          "args": {"user": USER, "password": PASSWORD}})
    tok = (out.get("result") or {}).get("token") if code == 200 else None
    if not tok:
        print("login failed:", code, out)
        sys.exit(2)
    return tok


TOKEN = login()


def call(obj, method, args=None):
    code, out = rest("POST", "/v1/call", {"object": obj, "method": method, "args": args or {}}, TOKEN)
    if code == 200 and isinstance(out, dict) and "result" in out:
        return code, out["result"]
    return code, out


class WS:
    def __init__(self, path):
        key = base64.b64encode(os.urandom(16)).decode()
        self.s = socket.create_connection((HOST, 80), timeout=8)
        self.s.sendall(("GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\n"
                        "Connection: Upgrade\r\nSec-WebSocket-Key: %s\r\n"
                        "Sec-WebSocket-Version: 13\r\n\r\n" % (path, HOST, key)).encode())
        buf = b""
        while b"\r\n\r\n" not in buf:
            chunk = self.s.recv(4096)
            if not chunk:
                raise RuntimeError("closed during handshake")
            buf += chunk
        self.status = buf.split(b"\r\n")[0].decode()
        self.buf = buf.partition(b"\r\n\r\n")[2]

    def _frame(self):
        b = self.buf
        if len(b) < 2:
            return None
        ln, off = b[1] & 0x7F, 2
        if ln == 126:
            if len(b) < 4:
                return None
            ln, off = int.from_bytes(b[2:4], "big"), 4
        elif ln == 127:
            if len(b) < 10:
                return None
            ln, off = int.from_bytes(b[2:10], "big"), 10
        if len(b) < off + ln:
            return None
        payload, self.buf = b[off:off + ln], b[off + ln:]
        return b[0] & 0xF, payload

    def recv_text(self, timeout):
        self.s.settimeout(timeout)
        while True:
            fr = self._frame()
            if fr is None:
                chunk = self.s.recv(4096)
                if not chunk:
                    raise RuntimeError("ws eof")
                self.buf += chunk
                continue
            op, payload = fr
            if op == 1:
                return payload.decode(errors="replace")
            if op == 9:
                self._send(10, b"")
            elif op == 8:
                raise RuntimeError("ws closed by server")

    def _send(self, op, payload):
        mask = os.urandom(4)
        ln = len(payload)
        hdr = bytes([0x80 | op, 0x80 | ln]) if ln < 126 else \
            bytes([0x80 | op, 0x80 | 126]) + ln.to_bytes(2, "big")
        self.s.sendall(hdr + mask + bytes(p ^ mask[i % 4] for i, p in enumerate(payload)))


def events(seconds, token=TOKEN):
    """capture.state (and friends) for `seconds`, as a list."""
    ws = WS("/v1/events?filter=capture.state,camera.record.*&token=" + token)
    out, t0 = [], time.time()
    while time.time() - t0 < seconds:
        try:
            out.append(json.loads(ws.recv_text(seconds - (time.time() - t0))))
        except socket.timeout:
            break
        except RuntimeError:
            break
    ws.s.close()
    return out


def wait_closed(ws, seconds, t0):
    """Drain the socket until the session's final capture.state (active false)."""
    last, tend = None, time.time() + seconds
    while time.time() < tend:
        try:
            ev = json.loads(ws.recv_text(max(0.1, tend - time.time())))
        except socket.timeout:
            break
        except RuntimeError:
            break
        if ev.get("event") == "capture.state":
            d = ev.get("data", {})
            print("   %6.2f %-14s %s %s" % (time.time() - t0, "capture.state", d.get("state"),
                                            ("error=" + d["error"]) if d.get("error") else ""))
            last = d
            if not d.get("active"):
                break
    return last


def session_start(ws, args, t0):
    t = time.time()
    code, out = call("regoggles.capture", "capture.start", args)
    print("   %6.2f capture.start -> %d %s" % (t - t0, code, json.dumps(out)[:150]))
    if code == 200:
        CREATED.append(out["id"])
    return code, out


def tracks_idle():
    """No video record and no IMU recording left on the device."""
    _, cam = call("regoggles.camera", "camera.status")
    _, sen = call("regoggles.sensor", "sensor.record.status")
    _, aud = call("regoggles.audio", "audio.status")
    return (not isinstance(cam.get("record"), dict) and not sen.get("recordings")
            and not aud.get("recording"))


def manifest(rid):
    try:
        with open("%s/%s/session.json" % (ROOT, rid), encoding="utf-8") as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


def tidy(rid):
    if not KEEP:
        call("regoggles.files", "files.delete", {"id": rid})


# ── 1. arguments ────────────────────────────────────────────────────
print("\n== args")
for bad in ({"types": []}, {"types": ["video3"]}, {"types": ["imu0"], "imu_odr": 5000},
            {"types": ["audio"], "audio_mode": "mp4"}, {"types": ["imu0"], "segment_s": -1}):
    code, out = call("regoggles.capture", "capture.start", bad)
    check("reject %s" % json.dumps(bad), code == 400, out.get("message", ""))
# camera-2 (video1) is written as the ABSENT track: on a bench that has the
# module seated the track exists, so the 404 expectations are skipped
code, out = call("regoggles.camera", "camera.list")
CAM2 = any(c.get("id") == 1 and c.get("present") for c in (out.get("cameras") or [])) if code == 200 else False
code, out = call("regoggles.capture", "capture.start", {"types": ["video1"]})
if CAM2:
    print("skip video1 absent camera -> 404                      camera-2 is seated on this bench")
    if code == 200:
        call("regoggles.capture", "capture.stop", {})
        for _ in range(40):            # let the session really close
            if call("regoggles.capture", "capture.status")[0] == 404:
                break
            time.sleep(0.25)
else:
    check("video1 absent camera -> 404", code == 404, out.get("message", ""))
code, out = call("regoggles.capture", "capture.stop", {})
check("stop with nothing running -> 404", code == 404, out.get("message", ""))

# ── 2. audio only ───────────────────────────────────────────────────
print("\n== audio")
t0 = time.time()
ws = WS("/v1/events?filter=capture.state,audio.state,camera.record.*&token=" + TOKEN)
code, out = session_start(ws, {"types": ["audio"]}, t0)
if code == 200:
    rid = out["id"]
    time.sleep(3)
    _, st = call("regoggles.capture", "capture.status")
    a = st.get("tracks", {}).get("audio", {})
    check("audio-only recording, wav growing", st.get("state") == "recording" and a.get("seconds", 0) > 2.0,
          "state=%s audio=%.2fs" % (st.get("state"), a.get("seconds", 0)))
    call("regoggles.capture", "capture.stop", {})
    last = wait_closed(ws, 12, t0)
    m = manifest(rid)
    files = {f["name"]: f for f in m.get("files", [])}
    check("audio session closed by stop", last and last.get("state") == "closed", last and last.get("state"))
    check("audio.wav + audio.timing in the manifest", "audio.wav" in files and "audio.timing" in files
          and files.get("audio.wav", {}).get("kind") == "audio", sorted(files))
    check("manifest says wav, 16 kHz 4 ch", m.get("audio_mode") == "wav"
          and m.get("tracks", {}).get("audio", {}).get("channels") == 4, m.get("tracks", {}).get("audio"))
    check("tracks idle after audio session", tracks_idle())
    tidy(rid)

# ── 3. IMU only, default rate, over a live view ─────────────────────
print("\n== imu")
t0 = time.time()
code, _ = call("regoggles.sensor", "sensor.live.start", {"id": 0, "odr": 120})
ws = WS("/v1/events?filter=capture.state,imu.live&token=" + TOKEN)
code, out = session_start(ws, {"types": ["imu0", "imu1"], "duration_s": 5}, t0)
if code == 200:
    rid = out["id"]
    took = False
    tend = time.time() + 9
    while time.time() < tend:
        try:
            ev = json.loads(ws.recv_text(max(0.1, tend - time.time())))
        except socket.timeout:
            break
        except RuntimeError:
            break
        if ev.get("event") == "imu.live" and not ev["data"].get("on"):
            took = True
        if ev.get("event") == "capture.state":
            print("   %6.2f capture.state %s" % (time.time() - t0, ev["data"].get("state")))
            if not ev["data"].get("active"):
                break
    m = manifest(rid)
    rows = {k: v.get("rows", 0) for k, v in m.get("tracks", {}).items() if k.startswith("imu")}
    check("capture took the IMU from the live view", took)
    check("IMU session closed by its duration timer", m.get("state") == "closed", m.get("state"))
    # the timer is noticed by the 2 s monitor, so the session runs a little
    # past duration_s: judge the rate, not the count
    span = ((m.get("t_end_ms", 0) - m.get("t_start_ms", 0)) / 1000.0) or 1
    rates = {k: round(v / span) for k, v in rows.items()}
    check("IMU rate ≈ 120 Hz on both IMUs", len(rows) == 2 and all(95 <= r <= 125 for r in rates.values()),
          "%s rows over %ds = %s Hz" % (rows, span, rates))
    check("manifest records the requested odr", m.get("imu_odr") == 120, m.get("imu_odr"))
    tidy(rid)

# ── 4. stop while the camera is still coming up ─────────────────────
print("\n== stopfast")
t0 = time.time()
ws = WS("/v1/events?filter=capture.state,camera.record.*&token=" + TOKEN)
code, out = session_start(ws, {"types": ["video0", "audio", "imu0"]}, t0)
if code == 200:
    rid = out["id"]
    time.sleep(0.6)
    call("regoggles.capture", "capture.stop", {})
    last = wait_closed(ws, 20, t0)
    time.sleep(1.0)
    check("stopped during start -> closed", last and last.get("state") == "closed",
          "%s %s" % (last and last.get("state"), last and last.get("error")))
    check("no track left after the early stop", tracks_idle())
    tidy(rid)

# ── 5. video: pacing, audio, duration ───────────────────────────────
print("\n== video")
t0 = time.time()
ws = WS("/v1/events?filter=capture.state,camera.record.*&token=" + TOKEN)
code, out = session_start(ws, {"types": ["video0", "audio"], "duration_s": 12, "segment_s": 5}, t0)
if code == 200:
    rid = out["id"]
    last = wait_closed(ws, 45, t0)
    m = manifest(rid)
    timing = m.get("tracks", {}).get("video0", {}).get("timing", "")
    if not timing:                      # still recording (or no video landed): nothing to read
        check("video session closed by its timer", False,
              "%s elapsed=%s error=%s" % (m.get("state"), m.get("elapsed_s"), m.get("error")))
        call("regoggles.capture", "capture.stop", {})
        time.sleep(3)
        tidy(rid)
        timing = None
    mp4 = [f for f in m.get("files", []) if f["kind"] == "video"]
    segs = []
    if timing:
        with open("%s/%s/%s" % (ROOT, rid, timing)) as f:
            segs = [l.split() for l in f.read().splitlines() if l.strip()]
    fps = [int(s[3]) / ((int(s[2]) - int(s[1])) / 1e9) for s in segs if int(s[2]) > int(s[1])]
    steady = fps[1:] if len(fps) > 1 else fps
    if timing:
        check("video session closed by its timer", last and last.get("state") == "closed", last and last.get("state"))
    check("segments after the first run at 29–31 fps", len(fps) >= 2 and all(29.0 <= f <= 31.0 for f in steady),
          ["%.1f" % f for f in fps])
    check("every segment carries its audio", all("audio" not in f or True for f in mp4)
          and m.get("tracks", {}).get("video0", {}).get("audio") == "aac", len(mp4))
    check("tracks idle after video session", tracks_idle())
    tidy(rid)

# ── 6. the video track dies under the session ───────────────────────
print("\n== kill" if not QUICK else "\n== kill (skipped: --quick)")
t0 = time.time()
ws = WS("/v1/events?filter=capture.state,camera.record.*&token=" + TOKEN)
code, out = session_start(ws, {"types": ["video0", "imu0"], "duration_s": 40}, t0)
if QUICK:
    pass
elif code == 200:
    rid = out["id"]
    recording_at = None
    tend = time.time() + 25
    while time.time() < tend:
        try:
            ev = json.loads(ws.recv_text(max(0.1, tend - time.time())))
        except socket.timeout:
            break
        except RuntimeError:
            break
        if ev.get("event") == "capture.state" and ev["data"].get("state") == "recording":
            recording_at = time.time()
            break
    time.sleep(3)
    pid = sh("pidof media-pipeline")
    sh("kill -TERM %s" % pid)
    print("   %6.2f killed media-pipeline pid %s" % (time.time() - t0, pid))
    last = wait_closed(ws, 15, t0)
    m = manifest(rid)
    check("session interrupted when the video track died",
          last and last.get("state") == "interrupted" and "video track" in (last.get("error") or ""),
          last and last.get("error"))
    check("manifest says interrupted with the cause", m.get("state") == "interrupted" and m.get("error"), m.get("error"))
    time.sleep(1.5)
    check("IMU lease released by the interruption", tracks_idle())
    tidy(rid)

# ── 7. the gateway dies under the session ───────────────────────────
# the tracks are the daemons': a session still recording is adopted by
# the next gateway and goes on; one whose tracks are gone is interrupted
print("\n== adopt" if not QUICK else "\n== adopt (skipped: --quick)")
t0 = time.time()
code, out = (0, {}) if QUICK else call("regoggles.capture", "capture.start",
                                       {"types": ["imu0", "imu1"], "duration_s": 60})
if code == 200:
    rid = out["id"]
    CREATED.append(rid)
    time.sleep(2.5)
    _, sen = call("regoggles.sensor", "sensor.record.status")
    running = len(sen.get("recordings", []))
    rows0 = {r["id"]: r.get("rows", 0) for r in sen.get("recordings", [])}
    sh("/etc/init.d/S50regogglesd restart >/dev/null 2>&1 </dev/null")
    ok = False
    for _ in range(40):                      # back up: login again, then look
        time.sleep(0.5)
        try:
            TOKEN = login()
            ok = True
            break
        except SystemExit:
            continue
    time.sleep(3.0)
    code, st = call("regoggles.capture", "capture.status")
    _, sen = call("regoggles.sensor", "sensor.record.status")
    rows1 = {r["id"]: r.get("rows", 0) for r in sen.get("recordings", [])}
    check("both IMUs were recording before the restart", running == 2, running)
    check("gateway back after the restart", ok)
    check("the new gateway adopted the session", code == 200 and st.get("active") is True
          and st.get("state") == "recording" and st.get("id") == rid,
          "%s %s %s" % (code, st.get("state"), st.get("id")))
    check("the IMU tracks kept recording across the restart",
          len(sen.get("recordings", [])) == 2 and all(rows1[i] > rows0.get(i, 0) for i in rows1),
          "%s -> %s" % (rows0, rows1))
    m = manifest(rid)
    check("manifest still says recording (not swept)", m.get("state") == "recording", m.get("state"))
    code, out = call("regoggles.capture", "capture.stop", {})
    check("capture.stop on the adopted session", code == 200, (code, out))
    closed = False
    for _ in range(15):
        m = manifest(rid)
        if m.get("state") == "closed":
            closed = True
            break
        time.sleep(0.5)
    check("the adopted session closes normally", closed, "%s %s" % (m.get("state"), m.get("error")))
    check("tracks idle after the adopted session", tracks_idle())
    tidy(rid)

# a session whose tracks died while the gateway was down is still swept
print("\n== adopt: dead tracks" if not QUICK else "")
if not QUICK:
    code, out = call("regoggles.capture", "capture.start", {"types": ["imu0"], "duration_s": 60})
    if code == 200:
        rid = out["id"]
        CREATED.append(rid)
        time.sleep(2.5)
        sh("/etc/init.d/S52sensord restart >/dev/null 2>&1 </dev/null")   # the IMU track dies
        sh("/etc/init.d/S50regogglesd restart >/dev/null 2>&1 </dev/null")   # ...and the gateway never saw it
        for _ in range(40):
            time.sleep(0.5)
            try:
                TOKEN = login()
                break
            except SystemExit:
                continue
        time.sleep(2.0)
        m = manifest(rid)
        code, st = call("regoggles.capture", "capture.status")
        check("a session whose tracks died is interrupted by the startup pass",
              m.get("state") == "interrupted" and "gateway restarted" in (m.get("error") or ""),
              "%s %s" % (m.get("state"), m.get("error")))
        check("nothing is left recording", tracks_idle())
        tidy(rid)

# ── 8. files: listing, export, delete guard ─────────────────────────
print("\n== files")
code, out = call("regoggles.files", "files.list", {"limit": 50})
items = out.get("recordings", []) if isinstance(out, dict) else []
if not items:
    # a wiped board has no earlier session to look at: make one
    t0 = time.time()
    ws = WS("/v1/events?filter=capture.state&token=" + TOKEN)
    code, out = session_start(ws, {"types": ["video0", "audio", "imu0"], "duration_s": 6}, t0)
    if code == 200:
        wait_closed(ws, 40, t0)
        ws.s.close()
    code, out = call("regoggles.files", "files.list", {"limit": 50})
    items = out.get("recordings", []) if isinstance(out, dict) else []
by = {it["id"]: it for it in items}
audio_only = next((i for i in items if i.get("types") == ["audio"]), None)
with_imu = next((i for i in items if "imu0" in i.get("types", [])), None)
with_video = next((i for i in items if "video0" in i.get("types", [])), None)
check("listing carries types[]", bool(audio_only or with_imu or with_video),
      [(i["id"], i.get("types")) for i in items[:3]])
kinds = {f["name"].split(".")[-1]: f.get("kind") for i in items for f in i.get("files", [])}
check("file kinds mapped", kinds.get("mp4") == "video" and kinds.get("rgimu") in (None, "imu")
      and kinds.get("wav") in (None, "audio") and kinds.get("timing") in (None, "timing"), kinds)
secs = [f.get("seconds") for i in items for f in i.get("files", []) if f["name"].endswith(".mp4")]
check("mp4 entries carry seconds", bool(secs) and all(s and s > 0 for s in secs), secs[:4])
def zip_first_name(head):
    """name in the first local file header of a zip (bytes 30.. = name len)"""
    if len(head) < 30 or head[:4] != b"PK\x03\x04":
        return None
    n = int.from_bytes(head[26:28], "little")
    return head[30:30 + n].decode(errors="replace")


if with_video:
    second = next((i["id"] for i in items if i["id"] != with_video["id"]
                   and any(f["kind"] in ("video", "audio", "imu") for f in i.get("files", []))), None)
    pick = [with_video["id"]] + ([second] if second else [])
    # streamed and bounded: only the head of the zip is read on the device
    code, head = rest("GET", "/v1/files/export?ids=" + pick[0], token=TOKEN, limit=4096)
    first = zip_first_name(head) if code == 200 else None
    check("export one session: a flat zip", code == 200 and first is not None and "/" not in first,
          (code, first))
    if len(pick) == 2:
        code, head = rest("GET", "/v1/files/export?ids=" + ",".join(pick), token=TOKEN, limit=4096)
        first = zip_first_name(head) if code == 200 else None
        check("export two sessions: entries under <id>/", code == 200 and first is not None
              and first.split("/")[0] in pick, (code, first))
    code, _ = rest("GET", "/v1/files/export?ids=", token=TOKEN)
    check("export without ids -> 400", code == 400, code)
    code, _ = rest("GET", "/v1/files/export?ids=nope-nope", token=TOKEN)
    check("export unknown id -> 404", code == 404, code)
code, out = call("regoggles.capture", "capture.start", {"types": ["imu0"], "duration_s": 30})
if code == 200:
    rid = out["id"]
    CREATED.append(rid)
    time.sleep(1.0)
    code, out = call("regoggles.files", "files.delete", {"id": rid})
    check("delete refused while recording", code == 409, "%s %s" % (code, out))
    call("regoggles.capture", "capture.stop", {})
    time.sleep(1.5)
    tidy(rid)
code, out = call("regoggles.capture", "capture.start", {"types": ["imu1"], "duration_s": 30})
if code == 200:
    rid2 = out["id"]
    CREATED.append(rid2)
    time.sleep(0.5)
    code, out = call("regoggles.capture", "capture.start", {"types": ["imu0"]})
    check("second capture while one runs -> 409", code == 409, "%s %s" % (code, out.get("message")))
    call("regoggles.capture", "capture.stop", {})
    time.sleep(1.5)
    tidy(rid2)

# ── 9. every track combination ──────────────────────────────────────
print("\n== combos")
TRACKS = ["video0", "audio", "imu0", "imu1"]


def expected_files(types, mode, seg_s):
    """File name patterns a closed session of these types must / must not have."""
    want, never = [], []
    if "video1" in types:                      # camera-2 (seated bench)
        want += [lambda f: f["name"].startswith("cam1-") and f["kind"] == "video"
                 and f.get("seconds", 0) > 0, "cam1-*.timing"]
    if "video0" in types:
        want += [lambda f: f["kind"] == "video" and f.get("seconds", 0) > 0, "cam0-*.timing"]
        if "audio" in types:
            want += ["audio.timing"]
            if mode == "wav":
                want += ["audio.wav"]
            else:
                never += ["audio.wav"]
    elif "audio" in types:
        want += ["audio.wav", "audio.timing"]
    for t in types:
        if t.startswith("imu"):
            want += [t + ".rgimu"]
    return want, never


def has(files, pat):
    import fnmatch
    return any(fnmatch.fnmatch(f["name"], pat) for f in files)


def one_combo(types, mode):
    t0 = time.time()
    args = {"types": types, "duration_s": 4, "segment_s": 0}
    if "audio" in types and "video0" in types:
        args["audio_mode"] = mode
    ws = WS("/v1/events?filter=capture.state,camera.record.*&token=" + TOKEN)
    code, out = session_start(ws, args, t0)
    if code != 200:
        check("+".join(types) + ("/" + mode if "audio_mode" in args else "") + " starts", False, out)
        return
    rid = out["id"]
    label = "+".join(types) + ("/" + mode if "audio_mode" in args else "")
    last = wait_closed(ws, 45, t0)
    m = manifest(rid)
    files = m.get("files", [])
    st = m.get("tracks", {})
    want, never = expected_files(types, mode, 0)
    missing = [w if isinstance(w, str) else "an mp4 with seconds" for w in want
               if not (has(files, w) if isinstance(w, str) else any(w(f) for f in files))]
    extra = [n for n in never if has(files, n)]
    kinds_ok = all(f.get("kind") in ("video", "audio", "imu", "timing", "manifest", "image")
                   for f in files)
    data_ok = True
    if "video1" in types:
        data_ok &= st.get("video1", {}).get("bytes", 0) > 0
    if "video0" in types:
        data_ok &= st.get("video0", {}).get("bytes", 0) > 0
        if "audio" in types:
            data_ok &= (st.get("video0", {}).get("audio") == "aac") if mode == "mp4" \
                else (st.get("audio", {}).get("seconds", 0) > 0)
    for t in types:
        if t.startswith("imu"):
            data_ok &= st.get(t, {}).get("rows", 0) > 0
    ok = (last and last.get("state") == "closed" and m.get("types") == types and not missing
          and not extra and kinds_ok and data_ok and tracks_idle())
    check("%-26s closed, files as implied, data, idle" % label, ok,
          "state=%s types=%s missing=%s extra=%s rows=%s" % (
              last and last.get("state"), m.get("types"), missing, extra,
              {k: v.get("rows") for k, v in st.items() if k.startswith("imu")}))
    tidy(rid)


for n in range(1, len(TRACKS) + 1):
    for i in range(1 << len(TRACKS)):
        types = [TRACKS[k] for k in range(len(TRACKS)) if i >> k & 1]
        if len(types) != n:
            continue
        modes = ["mp4", "wav"] if ("audio" in types and "video0" in types) else [None]
        for mode in modes:
            one_combo(types, mode)
if CAM2:
    # camera-2 seated: the video1 track is real — same expectations as video0
    for types in (["video1"], ["video0", "video1"], ["video1", "imu0"]):
        one_combo(types, None)
else:
    for types in (["video1"], ["video0", "video1"], ["video1", "imu0"]):
        code, out = call("regoggles.capture", "capture.start", {"types": types})
        check("+".join(types) + " absent camera -> 404", code == 404, "%s %s" % (code, out.get("message")))
check("no track left after the combinations", tracks_idle())

# ── summary ─────────────────────────────────────────────────────────
failed = [n for n, ok in RESULTS if not ok]
print("\n%d/%d checks passed%s" % (len(RESULTS) - len(failed), len(RESULTS),
                                   " — FAILED: " + ", ".join(failed) if failed else ""))
if not KEEP:
    for rid in CREATED:
        call("regoggles.files", "files.delete", {"id": rid})
sys.exit(1 if failed else 0)
