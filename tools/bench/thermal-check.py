#!/usr/bin/env python3
"""thermal-check — the over-temperature policy, with the cpu temperature emulated.

    RG_PW=<root password> python3 /tmp/thermal-check.py

On the glasses, as root. sysd reads the cpu thermal zone; this script writes
that zone's emul_temp (cleared again in every exit path), shortens the enter,
exit and averaging times for the run and restores what it found.

  1. t1 / t2 / t3 emulated → level 1 / 2 / 3, each with its sys.thermal
     event and a line in the thermal log
  2. level 1: a running record's bitrate is capped in place (same session)
  3. level 2: the preview sinks are held and the record carries on;
     camera.stream.start → 409 with reason thermal
  4. back to 1: the sinks come back by themselves (camera.stream.up),
     still the same record
  5. level 3: the record is stopped (reason thermal); camera.record.start
     and capture.start → 409 with reason thermal
  6. capture auto_resume: a session stopped at 3 continues at 2 with
     resumed_from; capture.stop while it waits → resume cancelled
  7. level 1: a download from a client that is not on the USB cable is paced
  5b. shutdown_c → level 4 (both indicators flash fast); cooling inside the 3 s grace
      cancels it (immediate). --poweroff instead lets it power the board off; after the
      reboot --after checks last_shutdown_c and the log.
  8. kernel wall: trips 70 / 70 / 85 on the three zones (the clamp point is
     fixed, whatever T3), synced
Levels 1-3 compare the temperature averaged over avg_s; the run shortens that
window too (5 s) and restores it.
Exit code 0 only if every executed check passed.
"""
from __future__ import annotations

import base64
import glob
import json
import os
import shutil
import socket
import struct
import sys
import threading
import time
import urllib.error
import urllib.request

BASE = "http://127.0.0.1"
LOG = "/mnt/UDISK/regoggles-thermal.log"
RESULTS: list[tuple[str, bool, str]] = []
CREATED: list[str] = []
REC_DIR = "/mnt/UDISK/recordings/thermal-check"


POWEROFF = "--poweroff" in sys.argv


def check(name: str, ok: bool, detail="") -> bool:
    RESULTS.append((name, bool(ok), str(detail)[:110]))
    print("%s %-68s %s" % ("PASS" if ok else "FAIL", name, str(detail)[:110]), flush=True)
    return bool(ok)


class Api:
    def __init__(self, password: str):
        self.tok = ""
        st, r = self.call("regoggles.auth", "auth.login", {"user": "root", "password": password}, public=True)
        if st != 200 or not (r or {}).get("token"):
            raise SystemExit("login failed: %s %s" % (st, r))
        self.tok = r["token"]

    def call(self, obj: str, method: str, args=None, public: bool = False, timeout=25):
        body = json.dumps({"object": obj, "method": method, "args": args or {}}).encode()
        headers = {"Content-Type": "application/json"}
        if self.tok and not public:
            headers["Authorization"] = "Bearer " + self.tok
        req = urllib.request.Request(BASE + "/v1/call", data=body, headers=headers)
        try:
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                j = json.loads(resp.read())
                return resp.status, j.get("result", j)
        except urllib.error.HTTPError as e:
            try:
                return e.code, json.loads(e.read())
            except Exception:
                return e.code, {}

    def thermal(self) -> dict:
        st, r = self.call("regoggles.system", "sys.thermal")
        return r if st == 200 and isinstance(r, dict) else {}

    def camera(self) -> dict:
        st, r = self.call("regoggles.camera", "camera.status")
        return r if st == 200 and isinstance(r, dict) else {}

    def capture(self) -> dict:
        st, r = self.call("regoggles.capture", "capture.status")
        return r if st == 200 and isinstance(r, dict) else {}


class Events:
    """raw websocket on /v1/events, read in a thread; since(t0) hands over what arrived after t0"""

    def __init__(self, api: Api, flt: str):
        key = base64.b64encode(os.urandom(16)).decode()
        self.sk = socket.create_connection(("127.0.0.1", 80), timeout=10)
        path = "/v1/events?filter=%s&token=%s" % (flt, api.tok)
        self.sk.sendall(("GET %s HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n" % (path, key)).encode())
        buf = b""
        while b"\r\n\r\n" not in buf:
            buf += self.sk.recv(4096)
        self.rest = buf.partition(b"\r\n\r\n")[2]
        self.ev: list[tuple[float, str, dict]] = []
        self.sk.settimeout(0.5)
        self.alive = True
        self.th = threading.Thread(target=self._read, daemon=True)
        self.th.start()

    def _read(self) -> None:
        while self.alive:
            try:
                d = self.sk.recv(65536)
            except socket.timeout:
                continue
            except OSError:
                break
            if not d:
                break
            self.rest += d
            while len(self.rest) >= 2:
                ln = self.rest[1] & 0x7F
                off = 2
                if ln == 126:
                    ln = struct.unpack(">H", self.rest[2:4])[0]
                    off = 4
                if self.rest[1] & 0x80:
                    off += 4
                if len(self.rest) < off + ln:
                    break
                payload = self.rest[off:off + ln]
                self.rest = self.rest[off + ln:]
                try:
                    j = json.loads(payload.decode(errors="replace"))
                except ValueError:
                    continue
                self.ev.append((time.time(), j.get("event", ""), j.get("data") or {}))

    def since(self, t0: float, name: str = "") -> list[dict]:
        return [d for t, e, d in self.ev if t >= t0 and (not name or e == name)]

    def close(self) -> None:
        self.alive = False
        try:
            self.sk.close()
        except OSError:
            pass


def cpu_zone() -> str:
    for z in sorted(glob.glob("/sys/class/thermal/thermal_zone*")):
        try:
            if open(z + "/type").read().strip() == "cpu_thermal_zone":
                return z
        except OSError:
            continue
    raise SystemExit("no cpu thermal zone")


def emulate(zone: str, temp_c: int) -> None:
    """the cpu zone's emulated reading in °C; 0 = the sensor again"""
    with open(zone + "/emul_temp", "w") as f:
        f.write("%d\n" % (temp_c * 1000))


def wait_level(api: Api, want: int, timeout: float):
    t0 = time.time()
    lv = -1
    while time.time() - t0 < timeout:
        lv = api.thermal().get("level", -1)
        if lv == want:
            return True, lv, time.time() - t0
        time.sleep(0.4)
    return False, lv, time.time() - t0


def download_rate(api: Api, sid: str, name: str, limit_s: float = 20.0) -> tuple[int, float]:
    """bytes and seconds of one file download from this (non-USB) client"""
    req = urllib.request.Request(BASE + "/v1/files/download?id=%s&name=%s" % (sid, name))
    req.add_header("Authorization", "Bearer " + api.tok)
    t0 = time.time()
    n = 0
    with urllib.request.urlopen(req, timeout=60) as resp:
        while True:
            chunk = resp.read(65536)
            if not chunk:
                break
            n += len(chunk)
    return n, max(time.time() - t0, 0.001)


def log_tail(n: int = 400) -> str:
    try:
        with open(LOG) as f:
            return f.read()[-n:]
    except OSError:
        return ""


def main() -> int:
    pw = os.environ.get("RG_PW")
    if not pw:
        print("RG_PW (root password) required", file=sys.stderr)
        return 2
    if os.geteuid() != 0:
        print("run as root: emul_temp is root-only", file=sys.stderr)
        return 2
    if "--after" in sys.argv:
        # the reboot after --poweroff: the reading of that shutdown is kept
        api = Api(pw)
        th = api.thermal()
        sd = th.get("thresholds", {}).get("shutdown_c", 0)
        check("last_shutdown_c is the over-temperature power-off",
              sd and th.get("last_shutdown_c", 0) > sd, (th.get("last_shutdown_c"), th.get("last_shutdown_epoch_ms")))
        tail = log_tail(200000)
        check("the thermal log says the previous boot ended by the thermal shutdown",
              "previous boot ended by the thermal shutdown" in tail)
        print("==== %d checks, %d passed, %d failed ====" % (n_pass + n_fail, n_pass, n_fail))
        return 0 if not n_fail else 1
    zone = cpu_zone()
    api = Api(pw)
    th0 = api.thermal()
    CONF_AT_START = os.path.exists("/etc/regoggles/thermal.conf")
    thr, lim = th0.get("thresholds", {}), th0.get("limits", {})
    real = int(open(zone + "/temp").read()) / 1000.0
    if th0.get("level") != 0 or real >= thr.get("t1", 65) - thr.get("hysteresis", 5):
        print("too warm or already limited to start: level %s, %.1f C" % (th0.get("level"), real), file=sys.stderr)
        return 2
    ev = Events(api, "sys.thermal,camera.stream.up,camera.stream.down,camera.record.stop,capture.state")
    time.sleep(0.5)
    try:
        print("== 0. a finished session to download later ==")
        st, r = api.call("regoggles.capture", "capture.start",
                         {"types": ["video0"], "duration_s": 4, "segment_s": 0})
        dl_sid = r.get("id", "") if st == 200 else ""
        if dl_sid:
            CREATED.append(dl_sid)
        for _ in range(30):
            if not api.capture().get("active"):
                break
            time.sleep(0.5)
        # the list is rebuilt in the background: right after a session (or a
        # gateway restart) the first answer may still be the previous page
        rec = {}
        for _ in range(10):
            st, fl = api.call("regoggles.files", "files.list", {"limit": 8})
            rec = next((x for x in ((fl or {}).get("recordings") or []) if x.get("id") == dl_sid), {}) \
                if isinstance(fl, dict) else {}
            if rec.get("files"):
                break
            time.sleep(1)
        dl_name = next((f["name"] for f in (rec.get("files") or []) if f["name"].endswith(".mp4")), "")
        check("a short session for the download test", bool(dl_name), dl_name)

        api.call("regoggles.system", "sys.thermal.set", {"enter_s": 1, "exit_s": 2, "avg_s": 5})
        time.sleep(0.5)

        print("== 1 + 2. level 1: bitrate capped in place, downloads paced ==")
        st, r = api.call("regoggles.camera", "camera.stream.start", {"cam": 0, "sinks": ["rtsp"]})
        check("preview on cam 0 starts at level 0", st == 200, (st, r))
        st, r = api.call("regoggles.camera", "camera.record.start", {"cams": [0], "dir": REC_DIR})
        rec0 = api.camera().get("record", {}).get("id", "")
        check("record on cam 0 starts at level 0", st == 200 and bool(rec0), (st, r))
        br_req = (api.camera().get("cams") or [{}])[0].get("main", {}).get("bitrate_req", 0)
        t0 = time.time()
        log_mark = len(log_tail(200000))
        emulate(zone, thr["t1"] + 1)
        ok, lv, secs = wait_level(api, 1, 12)
        check("t1 emulated → level 1", ok, "level %s %.1fs" % (lv, secs))
        check("sys.thermal event for level 1",
              any(d.get("level") == 1 for d in ev.since(t0, "sys.thermal")))
        check("a line in the thermal log", "level 1 (limited)" in log_tail(200000)[log_mark:])
        lim = api.thermal().get("limits", {})          # what level 1 asks for
        cams = api.camera().get("cams") or [{}]
        br = cams[0].get("main", {}).get("bitrate", 0)
        check("level 1: the record's bitrate is capped in place",
              api.camera().get("record", {}).get("id") == rec0 and 0 < br <= lim.get("bitrate", 0) < br_req,
              "now %d, asked %d, cap %d" % (br, br_req, lim.get("bitrate")))
        cap = lim.get("down_bytes_per_s", 0)
        if dl_name and cap:
            n, secs = download_rate(api, dl_sid, dl_name)
            # one token bucket: a burst of at most cap bytes, then cap bytes/s
            check("level 1: a download from a non-USB client is paced",
                  secs >= (max(n - cap, 0) / cap) * 0.85,
                  "%.0f kB in %.1fs (cap %d B/s)" % (n / 1000, secs, cap))
        else:
            check("level 1: a download from a non-USB client is paced", False, "no file or no cap")

        print("== 3. level 2: sinks held, the record carries on ==")
        t0 = time.time()
        emulate(zone, thr["t2"] + 1)
        ok, lv, secs = wait_level(api, 2, 12)
        check("t2 emulated → level 2", ok, "level %s %.1fs" % (lv, secs))
        time.sleep(1.5)          # camerad applies the level on its own follow-up
        downs = ev.since(t0, "camera.stream.down")
        check("camera.stream.down with reason thermal",
              any(d.get("cam") == 0 and d.get("reason") == "thermal" for d in downs), downs[-2:])
        cam = api.camera()
        check("the record carries on (same session) with its sinks held",
              cam.get("record", {}).get("id") == rec0 and (cam.get("cams") or [{}])[0].get("paused") is True,
              {k: (cam.get("cams") or [{}])[0].get(k) for k in ("active", "paused")})
        st, r = api.call("regoggles.camera", "camera.stream.start", {"cam": 0, "sinks": ["rtsp"]})
        check("camera.stream.start at level 2 → 409 with reason thermal",
              st == 409 and r.get("reason") == "thermal", (st, r))

        print("== 4. back to level 1: the sinks come back by themselves ==")
        t0 = time.time()
        emulate(zone, thr["t1"] - 1)
        ok, lv, secs = wait_level(api, 1, 12)
        check("below t2 → level 1", ok, "level %s %.1fs" % (lv, secs))
        ups = []
        for _ in range(20):
            ups = ev.since(t0, "camera.stream.up")
            if ups:
                break
            time.sleep(0.5)
        check("camera.stream.up without a new start", any(d.get("cam") == 0 for d in ups), ups[-2:])
        cam = api.camera()
        check("preview back in the same record (not paused)",
              cam.get("record", {}).get("id") == rec0 and (cam.get("cams") or [{}])[0].get("paused") is False,
              {k: (cam.get("cams") or [{}])[0].get(k) for k in ("active", "paused", "frames")})
        api.call("regoggles.camera", "camera.record.stop", {})
        api.call("regoggles.camera", "camera.stream.stop", {"cam": 0})
        for _ in range(20):
            if not api.camera().get("record"):
                break
            time.sleep(0.5)
        check("record and preview stopped by hand at level 1", not api.camera().get("record"))

        print("== 5. level 3: the record is stopped, nothing may start ==")
        st, r = api.call("regoggles.camera", "camera.record.start", {"cams": [0], "dir": REC_DIR})
        rec1 = api.camera().get("record", {}).get("id", "")
        check("record on cam 0 starts at level 1", st == 200 and bool(rec1), (st, r))
        t0 = time.time()
        emulate(zone, thr["t3"] + 1)
        ok, lv, secs = wait_level(api, 3, 12)
        check("t3 emulated → level 3", ok, "level %s %.1fs" % (lv, secs))
        stops = []
        for _ in range(20):
            stops = ev.since(t0, "camera.record.stop")
            if stops:
                break
            time.sleep(0.5)
        check("the record is stopped with reason thermal",
              any(d.get("reason") == "thermal" for d in stops) and not api.camera().get("record"), stops[-2:])
        st, r = api.call("regoggles.camera", "camera.record.start", {"cams": [0], "dir": REC_DIR})
        check("camera.record.start at level 3 → 409 with reason thermal",
              st == 409 and r.get("reason") == "thermal", (st, r))
        st, r = api.call("regoggles.capture", "capture.start", {"types": ["video0"], "duration_s": 5})
        check("capture.start at level 3 → 409 with reason thermal",
              st == 409 and r.get("reason") == "thermal", (st, r))

        print("== 5b. too hot: the shutdown warning, cancelled by cooling ==")
        if POWEROFF:
            emulate(zone, thr["shutdown_c"] + 1)
            ok, lv, secs = wait_level(api, 4, 12)
            check("shutdown_c emulated → level 4 (shutdown)", ok, "level %s %.1fs" % (lv, secs))
            print("the board powers off in 3 s; boot it again and run with --after", flush=True)
            time.sleep(8)
            check("--poweroff: the board is gone", False, "still answering after the grace")
            return 1
        t0 = time.time()
        emulate(zone, thr["shutdown_c"] + 1)
        ok, lv, secs = wait_level(api, 4, 12)
        check("shutdown_c emulated → level 4 (shutdown)", ok, "level %s %.1fs" % (lv, secs))
        check("sys.thermal event for level 4", any(d.get("level") == 4 for d in ev.since(t0, "sys.thermal")))
        emulate(zone, thr["t3"] - 1)            # inside the 3 s grace
        ok, lv, secs = wait_level(api, 3, 6)
        check("cooling inside the grace cancels it: back to level 3 at once", ok, "level %s %.1fs" % (lv, secs))
        time.sleep(4)                            # past the grace
        check("the board is still up after the grace", api.thermal().get("level") == 3)
        tail = log_tail(200000)[log_mark:]
        check("the log has the warning and the cancellation",
              "level 4 (shutdown)" in tail and "shutdown in 3000 ms" in tail and "shutdown cancelled" in tail)

        print("== 6. capture auto_resume ==")
        emulate(zone, thr["t1"] - 1)
        ok, lv, secs = wait_level(api, 2, 12)
        check("below t3 → level 2", ok, "level %s %.1fs" % (lv, secs))
        st, r = api.call("regoggles.capture", "capture.start",
                         {"types": ["video0"], "duration_s": 600, "auto_resume": True})
        sid = r.get("id", "") if st == 200 else ""
        if sid:
            CREATED.append(sid)
        check("a 600 s session with auto_resume starts at level 2", st == 200 and r.get("accepted") is True, (st, r))
        for _ in range(40):        # let it record a few seconds: the continuation gets the time left
            if api.capture().get("state") == "recording":
                break
            time.sleep(0.5)
        time.sleep(4)
        t0 = time.time()
        emulate(zone, thr["t3"] + 1)
        ok, lv, secs = wait_level(api, 3, 12)
        check("t3 again → level 3", ok, "level %s %.1fs" % (lv, secs))
        cs = {}
        for _ in range(24):
            cs = api.capture()
            if cs.get("resume") == "waiting":
                break
            time.sleep(0.5)
        check("the session is interrupted by the policy and waits to continue",
              cs.get("state") == "interrupted" and cs.get("resume") == "waiting" and "thermal" in str(cs.get("error")),
              {k: cs.get(k) for k in ("state", "error", "resume")})
        emulate(zone, thr["t1"] - 1)
        ok, lv, secs = wait_level(api, 2, 12)
        check("below t3 → level 2 again", ok, "level %s %.1fs" % (lv, secs))
        cs2 = {}
        for _ in range(30):
            cs2 = api.capture()
            if cs2.get("active") and cs2.get("resumed_from") == sid:
                break
            time.sleep(0.5)
        if cs2.get("id") and cs2.get("id") != sid:
            CREATED.append(cs2["id"])
        check("it continues as a new session with the time left",
              cs2.get("active") is True and cs2.get("resumed_from") == sid
              and 0 < (cs2.get("duration_s") or 0) < 600,
              {k: cs2.get(k) for k in ("id", "resumed_from", "duration_s")})
        api.call("regoggles.capture", "capture.stop", {})
        for _ in range(20):
            if not api.capture().get("active"):
                break
            time.sleep(0.5)
        check("the continuation stops normally", api.capture().get("state") == "closed", api.capture().get("state"))
        st, r = api.call("regoggles.capture", "capture.start",
                         {"types": ["video0"], "duration_s": 600, "auto_resume": True})
        sid2 = r.get("id", "") if st == 200 else ""
        if sid2:
            CREATED.append(sid2)
        emulate(zone, thr["t3"] + 1)
        ok, lv, secs = wait_level(api, 3, 12)
        cs = {}
        for _ in range(24):
            cs = api.capture()
            if cs.get("resume") == "waiting":
                break
            time.sleep(0.5)
        api.call("regoggles.capture", "capture.stop", {})
        time.sleep(1)
        check("capture.stop while it waits → the continuation is dropped",
              cs.get("resume") == "waiting" and api.capture().get("resume") == "cancelled",
              api.capture().get("resume"))

        print("== 7 + 8. cool down, kernel wall ==")
        emulate(zone, 40)
        ok, lv, secs = wait_level(api, 0, 20)
        check("40 C emulated → back to level 0 one step at a time", ok, "level %s %.1fs" % (lv, secs))
        th = api.thermal()
        k = th.get("kernel", {})
        check("kernel wall: the CPUs are clamped from 70 C, power-off at 85, synced",
              k.get("throttle_c") == 70 and k.get("critical_c") == 85 and k.get("synced") is True, k)
        trips = []
        for z in sorted(glob.glob("/sys/class/thermal/thermal_zone*")):
            t = sorted(int(open(z + "/trip_point_%d_temp" % i).read()) for i in range(3))
            trips.append("%s %s" % (open(z + "/type").read().strip().replace("_thermal_zone", ""), t))
        check("the three zones carry 70 / 70 / 85",
              all(t.split(" ", 1)[1] == "[70000, 70000, 85000]" for t in trips), trips)

        # ── 9. policy disable / re-enable ──────────────────────────
        print("\n== 9. policy enabled false drops to level 0 immediately ==")
        emulate(zone, thr["t1"] + 1)
        ok_up, _, _ = wait_level(api, 1, 12)
        st, r = api.call("regoggles.system", "sys.thermal.set", {"enabled": False})
        time.sleep(2)
        th_off = api.thermal()
        check("enabled=false drops level 1 -> 0 and holds at 0 while hot",
              ok_up and st == 200 and r.get("enabled") is False and r.get("level") == 0
              and th_off.get("enabled") is False and th_off.get("level") == 0,
              (ok_up, st, r.get("enabled"), th_off.get("level")))
        emulate(zone, 0)
        st, r = api.call("regoggles.system", "sys.thermal.set", {"enabled": True})
        check("enabled=true re-enables the policy",
              st == 200 and r.get("enabled") is True, (st, r.get("enabled")))
    finally:
        emulate(zone, 0)
        api.call("regoggles.capture", "capture.stop", {})
        api.call("regoggles.camera", "camera.record.stop", {})
        api.call("regoggles.camera", "camera.stream.stop", {"cam": 0})
        api.call("regoggles.camera", "camera.stream.stop", {"cam": 1})
        api.call("regoggles.system", "sys.thermal.set",
                 {"enabled": True, "enter_s": thr.get("enter_s", 5), "exit_s": thr.get("exit_s", 30),
                  "avg_s": thr.get("avg_s", 30)})
        if not CONF_AT_START:
            # the run leaves no configuration file behind when there was none
            # (sysd keeps the restored values in memory; the file is only read at boot)
            try:
                os.remove("/etc/regoggles/thermal.conf")
            except OSError:
                pass
        for _ in range(30):
            if api.thermal().get("level") == 0:
                break
            time.sleep(1)
        for sid in CREATED:
            api.call("regoggles.files", "files.delete", {"id": sid})
        shutil.rmtree(REC_DIR, ignore_errors=True)
        ev.close()
        th = api.thermal()
        print("\ncleanup: level %s, temp %.1f C, enter %ss exit %ss, %d session(s) deleted"
              % (th.get("level"), int(open(zone + "/temp").read()) / 1000.0,
                 th.get("thresholds", {}).get("enter_s"), th.get("thresholds", {}).get("exit_s"), len(CREATED)))
        check("left at level 0 with the real reading and the thresholds as found",
              th.get("level") == 0 and th.get("thresholds", {}).get("exit_s") == thr.get("exit_s"))

    failed = [n for n, ok, _ in RESULTS if not ok]
    print("\n==== %d checks, %d passed, %d failed ====" % (len(RESULTS), len(RESULTS) - len(failed), len(failed)))
    for n in failed:
        print("   FAIL", n)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
