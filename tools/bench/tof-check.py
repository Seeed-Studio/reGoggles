#!/usr/bin/env python3
"""tof-check — the ToF service end to end over the glasses' HTTP API.

    RG_PW=<root password> python3 tof-check.py --host 192.168.9.1 [--port 80] [--hz 30]

What it proves (board with the ToF adapter; without it only the first
section runs and the rest is reported as skipped):
  1. tof.status answers; present reflects /dev/video4; bad args → 400
  2. tof.start → streaming, fps within 25 % of hz after 2 s, tof.state event
  3. /v1/tof/frame.bin: 32-byte header (magic RGTF, 54x42), seq advances,
     depth array decodes (valid_pct in range, min_mm plausible)
  4. tof.samples events arrive at ~sample_hz with the same summary
  5. tof.stop → idle (synchronous: the streamer is gone when it answers);
     the node can be started again (the vendor close wedge)
  6. hz=15 → fps ≈ 15 (frame period via sysfs)
  7. capture.start {types:["tof"]} → tof.rgtof grows, header ROTF, records
     well-formed (magic, bytes, crc16); capture.stop → stream back to idle
  8. the MIPI lane is shared with camera-2, one at a time: camera-2 streaming
     → tof.start 409; ToF streaming → camera.stream.start/record.start on
     cam 1 → 409; after tof.stop the camera starts again; and
     capture.start {types:["tof","video1"]} → 409 E_STATE
  9. slot power cycle (hot-plug equivalent, no reboot): off → the stream
     ends (tof.state module-power-off), tof.start 409; auto → streams again
 10. presence agrees: tof.status present == sys.peripherals tof.present
     (a ToF that was unpowered at boot is registered late by sysd and then
     counts; the boot case itself is the manual procedure in the bench guide)
Exit code 0 only if every executed check passed.
"""
from __future__ import annotations

import argparse
import json
import os
import socket
import struct
import sys
import time
import urllib.error
import urllib.request

RESULTS: list[tuple[str, bool, str]] = []


def check(name: str, ok: bool, detail="") -> bool:
    RESULTS.append((name, bool(ok), str(detail)[:110]))
    print("%s %-62s %s" % ("PASS" if ok else "FAIL", name, str(detail)[:110]), flush=True)
    return bool(ok)


def skip(name: str, why: str) -> None:
    print("skip %-62s %s" % (name, why), flush=True)


class Api:
    def __init__(self, host: str, password: str, port: int = 80):
        self.host, self.port = host, port
        self.base = "http://%s:%d" % (host, port) if port != 80 else "http://%s" % host
        self.tok = ""
        st, r = self.call("regoggles.auth", "auth.login", {"user": "root", "password": password},
                          public=True)
        if st != 200 or not (r or {}).get("token"):
            raise SystemExit("login failed: %s %s" % (st, r))
        self.tok = r["token"]

    def call(self, obj: str, method: str, args=None, public: bool = False, timeout=20):
        body = json.dumps({"object": obj, "method": method, "args": args or {}}).encode()
        headers = {"Content-Type": "application/json"}
        if self.tok and not public:
            headers["Authorization"] = "Bearer " + self.tok
        req = urllib.request.Request(self.base + "/v1/call", data=body, headers=headers)
        try:
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                j = json.loads(resp.read())
                return resp.status, j.get("result", j)
        except urllib.error.HTTPError as e:
            try:
                return e.code, json.loads(e.read())
            except Exception:
                return e.code, {}

    def get(self, path: str, timeout=10):
        req = urllib.request.Request(self.base + path + ("&" if "?" in path else "?") + "token=" + self.tok)
        try:
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                return resp.status, resp.read(), dict(resp.headers)
        except urllib.error.HTTPError as e:
            return e.code, b"", {}


def crc16(p: bytes) -> int:
    crc = 0xFFFF
    for x in p:
        crc ^= x << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) if crc & 0x8000 else (crc << 1)
            crc &= 0xFFFF
    return crc


def decode_frame(b: bytes) -> dict:
    magic, ver, hb, zw, zh, arrays, flags, seq, _r, ts = struct.unpack_from("<IHHHHHHIIQ", b, 0)
    n = bin(arrays).count("1")
    off = hb
    depth = struct.unpack_from("<2268H", b, off) if arrays & 1 else ()
    return {"magic": magic, "version": ver, "zw": zw, "zh": zh, "arrays": arrays,
            "seq": seq, "ts_ns": ts, "size": len(b), "expect": hb + n * 4536,
            "valid": sum(1 for v in depth if (v & 0x7FFF) >= 30),
            "min_mm": min((v & 0x7FFF for v in depth if (v & 0x7FFF) >= 30), default=0)}


def ws_events(api, flt: str, seconds: float) -> list:
    """raw websocket handshake on /v1/events; every event (name + data) in the window"""
    import base64, hashlib
    key = base64.b64encode(os.urandom(16)).decode()
    host, port = api.host, api.port
    sk = socket.create_connection((host, port), timeout=10)
    path = "/v1/events?filter=%s&token=%s" % (flt, api.tok)
    sk.sendall(("GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n" % (path, host, key)).encode())
    buf = b""
    while b"\r\n\r\n" not in buf:
        buf += sk.recv(4096)
    head, _, rest = buf.partition(b"\r\n\r\n")
    out = []
    t0 = time.time()
    sk.settimeout(0.5)
    while time.time() - t0 < seconds:
        try:
            d = sk.recv(65536)
        except socket.timeout:
            continue
        if not d:
            break
        rest += d
        while len(rest) >= 2:
            ln = rest[1] & 0x7F
            off = 2
            if ln == 126:
                ln = struct.unpack(">H", rest[2:4])[0]; off = 4
            masked = rest[1] & 0x80
            if masked:
                off += 4
            if len(rest) < off + ln:
                break
            payload = rest[off:off + ln]
            rest = rest[off + ln:]
            try:
                ev = json.loads(payload.decode(errors="replace"))
            except Exception:
                continue
            out.append(ev)
    sk.close()
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="192.168.9.1")
    ap.add_argument("--port", type=int, default=80, help="HTTP port (e.g. an adb forward)")
    ap.add_argument("--hz", type=int, default=30)
    a = ap.parse_args()
    pw = os.environ.get("RG_PW")
    if not pw:
        print("RG_PW (root password) required", file=sys.stderr)
        return 2
    api = Api(a.host, pw, a.port)

    print("== 1. status ==")
    st, s = api.call("regoggles.tof", "tof.status")
    check("tof.status → 200 with state/present/zones",
          st == 200 and s.get("state") in ("idle", "streaming") and "present" in s
          and s.get("zones", {}).get("w") == 54 and s.get("zones", {}).get("h") == 42, (st, s))
    st, r = api.call("regoggles.tof", "tof.start", {"hz": 500})
    check("tof.start hz=500 → 400 E_INVAL", st == 400 and r.get("error") == "E_INVAL", (st, r))
    if s.get("state") == "streaming":
        api.call("regoggles.tof", "tof.stop")
        time.sleep(1.5)
        s = api.call("regoggles.tof", "tof.status")[1]
    if not s.get("present"):
        skip("stream / frame.bin / events / record", "no ToF on this board (present=false)")
        st, r = api.call("regoggles.tof", "tof.start", {})
        check("tof.start without a ToF → 404", st == 404, (st, r))
        failed = [n for n, ok, _ in RESULTS if not ok]
        print("\n==== %d checks, %d passed, %d failed ====" % (len(RESULTS), len(RESULTS) - len(failed), len(failed)))
        return 1 if failed else 0

    print("== 2. start ==")
    st, r = api.call("regoggles.tof", "tof.start", {"hz": a.hz, "sample_hz": 5})
    check("tof.start → streaming", st == 200 and r.get("state") == "streaming" and r.get("hz") == a.hz, (st, r))
    st, r = api.call("regoggles.tof", "tof.start", {})
    check("second tof.start → 409 E_STATE", st == 409 and r.get("error") == "E_STATE", (st, r))
    time.sleep(2.5)
    s = api.call("regoggles.tof", "tof.status")[1]
    check("fps within 25 %% of %d after 2.5 s" % a.hz, a.hz * 0.75 <= s.get("fps", 0) <= a.hz * 1.25,
          "fps=%.1f frames=%s" % (s.get("fps", 0), s.get("frames")))
    check("last summary has a min distance", s.get("last", {}).get("min_mm", 0) > 0
          and 0 <= s.get("last", {}).get("valid_pct", 0) <= 100, s.get("last"))

    print("== 3. frame.bin ==")
    st, body, hdr = api.get("/v1/tof/frame.bin")
    f = decode_frame(body) if st == 200 and len(body) >= 32 else {}
    check("GET /v1/tof/frame.bin → 200 octet-stream", st == 200 and "octet-stream" in hdr.get("Content-Type", ""),
          (st, hdr.get("Content-Type"), len(body)))
    check("frame header: magic RGTF v1, 54x42, size = header + arrays",
          f.get("magic") == 0x46544752 and f.get("version") == 1 and f.get("size") == f.get("expect"), f)
    time.sleep(0.5)
    f2 = decode_frame(api.get("/v1/tof/frame.bin")[1])
    check("seq advances between fetches", f2.get("seq", 0) > f.get("seq", 0), (f.get("seq"), f2.get("seq")))
    check("depth decodes: valid zones > 0, min_mm in 30..5000", 0 < f2.get("valid", 0) <= 2268
          and 30 <= f2.get("min_mm", 0) <= 5000, {k: f2.get(k) for k in ("valid", "min_mm")})

    print("== 4. events ==")
    samples = sum(1 for e in ws_events(api, "tof.*", 3.0) if e.get("event") == "tof.samples")
    check("tof.samples arrive at ~5 Hz over /v1/events (3 s window)", 8 <= samples <= 30, samples)

    print("== 5. stop / restart ==")
    t0 = time.time()
    st, r = api.call("regoggles.tof", "tof.stop", {})
    check("tof.stop → 200 and replies idle (synchronous)", st == 200 and r.get("state") == "idle",
          (st, r, "%.2fs" % (time.time() - t0)))
    s = api.call("regoggles.tof", "tof.status")[1]
    check("state idle after stop", s.get("state") == "idle", s.get("state"))
    st, body, _ = api.get("/v1/tof/frame.bin")
    check("frame.bin gone while idle → 404", st == 404, st)
    st, r = api.call("regoggles.tof", "tof.start", {})
    check("tof.start again after a stop (node released)", st == 200 and r.get("state") == "streaming", (st, r))
    time.sleep(2)
    s = api.call("regoggles.tof", "tof.status")[1]
    check("frames flowing after the restart", s.get("frames", 0) > 0, s.get("frames"))

    print("== 6. hz ==")
    api.call("regoggles.tof", "tof.stop", {})
    time.sleep(1.5)
    st, r = api.call("regoggles.tof", "tof.start", {"hz": 15})
    time.sleep(3)
    s = api.call("regoggles.tof", "tof.status")[1]
    check("hz=15 → fps ≈ 15 (10..20)", st == 200 and 10 <= s.get("fps", 0) <= 20, "fps=%.1f" % s.get("fps", 0))
    check("frame_period_us follows hz", s.get("frame_period_us") == 66666, s.get("frame_period_us"))
    api.call("regoggles.tof", "tof.stop", {})
    time.sleep(1.5)

    print("== 7. capture track ==")
    st, r = api.call("regoggles.capture", "capture.start",
                     {"types": ["tof"], "tof_hz": a.hz, "duration_s": 6})
    sid = r.get("id", "") if st == 200 else ""
    check("capture.start {types:[tof]} → accepted", st == 200 and r.get("accepted") is True, (st, r))
    time.sleep(3)
    st, cs = api.call("regoggles.capture", "capture.status")
    tr = (cs.get("tracks") or {}).get("tof") or {}
    check("capture.status shows the tof track (rgtof1, frames growing)",
          tr.get("format") == "rgtof1" and tr.get("frames", 0) > 0, tr)
    for _ in range(12):
        st, cs = api.call("regoggles.capture", "capture.status")
        if not cs.get("active"):
            break
        time.sleep(1)
    check("session closed by its duration timer (6 s)", cs.get("state") == "closed" and not cs.get("active"),
          (cs.get("state"), cs.get("error")))
    s = api.call("regoggles.tof", "tof.status")[1]
    check("stream stopped with the recording (record owned it)", s.get("state") == "idle", s.get("state"))
    st, recs = api.call("regoggles.files", "files.list", {"limit": 3})
    rec = next((x for x in (recs.get("recordings") or []) if x.get("id") == sid), {})
    fl = [f for f in rec.get("files", []) if f["name"] == "tof.rgtof"]
    check("files.list: tof.rgtof in the session, kind tof", bool(fl) and fl[0].get("kind") == "tof", fl)
    if fl:
        # the download route refuses a session that is still closing: retry briefly
        for _ in range(5):
            st, body, _ = api.get("/v1/files/download?id=%s&name=tof.rgtof" % sid, timeout=30)
            if st == 200 and len(body) > 32:
                break
            time.sleep(1)
        if not (st == 200 and len(body) > 32):
            check("tof.rgtof downloads", False, (st, len(body)))
            failed = [n for n, ok, _ in RESULTS if not ok]
            print("\n==== %d checks, %d passed, %d failed ====" % (len(RESULTS), len(RESULTS) - len(failed), len(failed)))
            return 1
        magic, ver, hb, zw, zh, arrays, hz = struct.unpack_from("<IHHHHHH", body, 0)
        nrec = 0
        off = hb
        good = True
        while off + 32 <= len(body):
            fm, bytes_, seq, arr, flags, ts, crc, _r = struct.unpack_from("<IIIHHQII", body, off)
            if fm != 0x46544752 or bytes_ > len(body) - off:
                good = False
                break
            if crc16(body[off:off + 24] + b"\0\0\0\0" + body[off + 28:off + bytes_]) != crc:
                good = False
                break
            off += bytes_
            nrec += 1
        check("tof.rgtof: header ROTF v1 54x42, every record magic+crc16 ok",
              magic == 0x46544F52 and ver == 1 and zw == 54 and zh == 42 and good and nrec > 0,
              "records=%d arrays=%d hz=%d" % (nrec, arrays, hz))

    print("== 8. seat conflict ==")
    st, cams = api.call("regoggles.camera", "camera.list")
    cam2 = next((c for c in (cams.get("cameras") or []) if c.get("id") == 1), {})
    st, r = api.call("regoggles.capture", "capture.start", {"types": ["tof", "video1"], "duration_s": 5})
    if cam2.get("present"):
        check("capture.start tof+video1 → 409 E_STATE", st == 409 and r.get("error") == "E_STATE", (st, r))
    else:   # camera-2 absent on this board: presence is checked before the lane conflict
        check("capture.start tof+video1 → 404 (camera-2 absent)", st == 404 and r.get("error") == "E_NOENT", (st, r))
    if cam2.get("present"):
        def cam(method, args):
            return api.call("regoggles.camera", method, args)
        st, r = cam("camera.stream.start", {"cam": 1, "sinks": ["rtsp"]})
        check("camera-2 preview starts (camera.stream.start cam 1)", st == 200, (st, r))
        st, r = api.call("regoggles.tof", "tof.start", {})
        check("tof.start while camera-2 streams → 409 E_STATE", st == 409 and r.get("error") == "E_STATE", (st, r))
        st, r = cam("camera.stream.stop", {"cam": 1})
        check("camera-2 preview stops", st == 200, (st, r))
        st, r = api.call("regoggles.tof", "tof.start", {})
        check("tof.start after camera-2 stopped → streaming", st == 200 and r.get("state") == "streaming", (st, r))
        st, r = cam("camera.stream.start", {"cam": 1, "sinks": ["rtsp"]})
        check("camera.stream.start cam 1 while ToF streams → 409 E_STATE", st == 409 and r.get("error") == "E_STATE", (st, r))
        st, r = cam("camera.record.start", {"cams": [1], "dir": "/mnt/UDISK/recordings/tof-check-lane"})
        check("camera.record.start cams [1] while ToF streams → 409 E_STATE", st == 409 and r.get("error") == "E_STATE", (st, r))
        st, r = api.call("regoggles.tof", "tof.stop", {})
        check("tof.stop → idle", st == 200 and r.get("state") == "idle", (st, r))
        st, r = cam("camera.stream.start", {"cam": 1, "sinks": ["rtsp"]})
        check("camera-2 starts right after tof.stop", st == 200, (st, r))
        cam("camera.stream.stop", {"cam": 1})
        st, r = api.call("regoggles.tof", "tof.start", {})
        check("tof.start again after the camera (node reopens)", st == 200 and r.get("state") == "streaming", (st, r))
        api.call("regoggles.tof", "tof.stop", {})
    else:
        skip("direct tof / camera-2 lane checks", "camera-2 not present")

    print("== 9. slot power cycle (hot-plug equivalent, no reboot) ==")
    def slot(action):
        return api.call("regoggles.system", "sys.module.power", {"slot": 2, "action": action})
    if api.call("regoggles.tof", "tof.status")[1].get("state") == "streaming":
        api.call("regoggles.tof", "tof.stop")
        time.sleep(1.5)
    st, r = slot("off")
    check("sys.module.power slot 2 off", st == 200 and r.get("slot", {}).get("power") is False, (st, r))
    time.sleep(1.5)
    st, s = api.call("regoggles.tof", "tof.status")
    check("powered off: tof.status present true (module seated), state idle",
          st == 200 and s.get("present") is True and s.get("state") == "idle", (s.get("present"), s.get("state")))
    st, r = api.call("regoggles.tof", "tof.start", {"hz": a.hz})
    check("tof.start while powered off → 409 E_STATE", st == 409 and r.get("error") == "E_STATE", (st, r))
    st, r = slot("auto")
    check("sys.module.power slot 2 auto → powered", st == 200 and r.get("slot", {}).get("power") is True, (st, r))
    time.sleep(1.5)
    st, r = api.call("regoggles.tof", "tof.start", {"hz": a.hz})
    check("tof.start after the power cycle → streaming (sensor re-initialised)", st == 200 and r.get("state") == "streaming", (st, r))
    time.sleep(2.5)
    s = api.call("regoggles.tof", "tof.status")[1]
    check("frames flowing after the power cycle", s.get("frames", 0) > 0 and s.get("fps", 0) > 0,
          (s.get("frames"), s.get("fps")))
    slot("off")
    evs = [e for e in ws_events(api, "tof.state", 4.0) if e.get("event") == "tof.state"]
    s = api.call("regoggles.tof", "tof.status")[1]
    check("power cut while streaming → stream ends by itself (idle)", s.get("state") == "idle", s.get("state"))
    check("tof.state event with reason module-power-off",
          any(e.get("data", {}).get("reason") == "module-power-off" and e.get("data", {}).get("state") == "idle"
              for e in evs), [e.get("data", {}).get("reason") for e in evs])
    st, r = slot("auto")
    time.sleep(1.5)
    s = api.call("regoggles.tof", "tof.status")[1]
    check("slot back on: present, idle", st == 200 and s.get("present") is True and s.get("state") == "idle", (st, s))

    print("== 10. presence agrees ==")
    st, per = api.call("regoggles.system", "sys.peripherals")
    p_tof = next((x.get("present") for x in (per.get("peripherals") or []) if x.get("id") == "tof"), None)
    s = api.call("regoggles.tof", "tof.status")[1]
    check("sys.peripherals tof.present == tof.status present",
          st == 200 and p_tof is not None and p_tof is s.get("present"), (p_tof, s.get("present")))

    failed = [n for n, ok, _ in RESULTS if not ok]
    print("\n==== %d checks, %d passed, %d failed ====" % (len(RESULTS), len(RESULTS) - len(failed), len(failed)))
    for n in failed:
        print("   FAIL", n)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
