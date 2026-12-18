#!/usr/bin/env python3
"""hotplug-check.py — extension-slot hot-plug on the real glasses, no reboot.

Runs ON the glasses (adb shell), straight over ubus as root — no password:

    python3 /tmp/hotplug-check.py [--cycles N]

The module is seated at boot; "hot-plug" is simulated the way the hardware
does it: the companion switches the slot's rail (sys.module.power off →
auto), which is also what a physical unplug/replug does to the devices.
What it proves, per slot (each part leaves the device as it found it):
  slot1-idle    off: camera-1 listed absent, camera-1 start → 404, the
                module IMU (imu-1) not listed / read → 404 while the body
                IMU (imu-0, always-on rail) keeps reading. auto: a camera-2
                stream and a record produce frames, both IMUs read again
  slot1-stream  camera-2 streaming: off → camera.stream.down with reason
                module-power-off, no frozen session, nothing respawns;
                auto → a new stream produces frames
  slot1-record  recording camera-2: off → camera.record.error, the record
                ends; auto → a new record produces frames
  slot1-imu     a live IMU stream: off → the stream ends (socket EOF, lease
                gone); auto → reads and a new stream work; the IMU
                identities are still right (sensord id 0/1 vs the raw iio
                device of 0x6b / 0x6a)
  slot2-tof     ToF: off → tof.state idle with reason; a .rgtof recorded
                across the cut stays valid (every record ROTF + crc);
                auto → stream and record work again
  cycles        N quick off/auto cycles, then camera-2, IMU and ToF all work
camera-1 not present (its cable): the camera-1 sections SKIP, the IMU ones run
Stdlib only. Exit code 0 iff every check passed.
"""
import json
import os
import socket
import struct
import subprocess
import sys
import threading
import time

RESULTS = []
CAM1 = True
CYCLES = 3
if "--cycles" in sys.argv:
    CYCLES = int(sys.argv[sys.argv.index("--cycles") + 1])
ROOT = "/mnt/UDISK/recordings"
EVENTS = ["camera.stream.down", "camera.stream.up", "camera.record.error",
          "tof.state", "sys.module.1", "sys.module.2"]


def check(name, ok, detail=""):
    RESULTS.append((name, bool(ok)))
    print("%s %-64s %s" % ("PASS" if ok else "FAIL", name, str(detail)[:140]), flush=True)


def skip(name, why):
    print("SKIP %-64s %s" % (name, why), flush=True)


def ubus(obj, method, args=None, timeout=30):
    cmd = ["ubus", "call", obj, method] + ([json.dumps(args)] if args is not None else [])
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        data = json.loads(p.stdout) if p.stdout.strip() else None
    except Exception as e:
        return 99, None, str(e)[:120]
    return p.returncode, data, (p.stderr or "").strip()[:120]


def section(title):
    print("\n== %s ==" % title, flush=True)


# ── events ────────────────────────────────────────────────────────────────
_lines = []
_lock = threading.Lock()


def _reader(pipe):
    for line in pipe:
        with _lock:
            _lines.append(line)


def events_start():
    p = subprocess.Popen(["ubus", "listen"] + EVENTS, stdout=subprocess.PIPE,
                         stderr=subprocess.DEVNULL, text=True, bufsize=1)
    threading.Thread(target=_reader, args=(p.stdout,), daemon=True).start()
    return p


def events_wait(name, pred, timeout=6):
    """The first event `name` whose data satisfies pred, within timeout."""
    t0 = time.time()
    while time.time() - t0 < timeout:
        with _lock:
            lines = list(_lines)
        for ln in lines:
            try:
                ev = json.loads(ln)
            except ValueError:
                continue
            if name in ev and pred(ev[name]):
                with _lock:
                    _lines.remove(ln)
                return ev[name]
        time.sleep(0.2)
    return None


def events_clear():
    with _lock:
        _lines.clear()


# ── helpers ───────────────────────────────────────────────────────────────
def power(slot, action):
    rc, d, e = ubus("regoggles.system", "sys.module.power", {"slot": slot, "action": action})
    return rc, d, e


def slot_state(slot):
    rc, d, _ = ubus("regoggles.system", "sys.modules")
    return next((s for s in (d or {}).get("slots", []) if s.get("id") == slot), {})


def cam_list():
    rc, d, _ = ubus("regoggles.camera", "camera.list")
    return {c["id"]: c for c in (d or {}).get("cameras", [])}


def cam_status(cam):
    rc, d, _ = ubus("regoggles.camera", "camera.status")
    d = d or {}
    c = next((x for x in d.get("cams", []) if x.get("id") == cam), {})
    return c, d.get("record") or {}


def frames_grow(cam, wait=12, min_frames=1):
    """True as soon as camera `cam` reports frames (10 s counter); a cold
    camera-2 start after a power cycle can take two processes (retry)."""
    t0 = time.time()
    c = {}
    while time.time() - t0 < wait:
        time.sleep(1)
        c, _ = cam_status(cam)
        if c.get("active") is True and (c.get("frames") or 0) >= min_frames:
            return True, c
        if c.get("active") is False and time.time() - t0 > 3:
            time.sleep(2)   # a respawn may be pending
    return False, c


def imus():
    rc, d, _ = ubus("regoggles.sensor", "sensor.list")
    return [s.get("id") for s in (d or {}).get("sensors", [])]


def imu_read(i):
    rc, d, e = ubus("regoggles.sensor", "sensor.imu.read", {"id": i})
    return rc, d, e


def imu_identity():
    """sensord id 0 must be the chip at 0x6b, id 1 the chip at 0x6a: the sign of
    the raw z of each iio device (by its i2c parent) matches sensord's az."""
    raw = {}
    base = "/sys/bus/iio/devices"
    for d in os.listdir(base):
        if not d.startswith("iio:device"):
            continue
        full = os.path.realpath("%s/%s" % (base, d))
        for addr in ("2-006b", "2-006a"):
            if "/%s/" % addr in full + "/":
                try:
                    raw[addr] = int(open("%s/%s/in_accel_z_raw" % (base, d)).read())
                except OSError:
                    pass
    got = {}
    for i, addr in ((0, "2-006b"), (1, "2-006a")):
        rc, d, _ = imu_read(i)
        if rc == 0 and d:
            got[i] = (d.get("az"), raw.get(addr))
    ok = len(got) == 2 and all(az is not None and r is not None and az * r > 0 and abs(az) > 0.5
                               for az, r in got.values())
    return ok, got


def tof_status():
    rc, d, _ = ubus("regoggles.tof", "tof.status")
    return d or {}


def tof_frames_grow(wait=6):
    time.sleep(wait)
    s = tof_status()
    return s.get("state") == "streaming" and (s.get("frames") or 0) > 0, s


def rgtof_valid(path):
    """ROTF v1 file (header magic ROTF, records RGTF): header + whole
    records, every record magic + crc16."""
    try:
        body = open(path, "rb").read()
    except OSError as e:
        return False, "read: %s" % e
    if len(body) < 32:
        return False, "short: %d bytes" % len(body)
    magic, ver, hb, zw, zh, arrays, hz = struct.unpack_from("<IHHHHHH", body, 0)
    if magic != 0x46544F52 or ver != 1 or zw != 54 or zh != 42:
        return False, "header %x v%d %dx%d" % (magic, ver, zw, zh)

    def crc16(p):
        crc = 0xFFFF
        for x in p:
            crc ^= x << 8
            for _ in range(8):
                crc = ((crc << 1) ^ 0x1021) if crc & 0x8000 else (crc << 1)
                crc &= 0xFFFF
        return crc

    off, nrec = hb, 0
    while off + 32 <= len(body):
        fm, nbytes, seq, arr, flags, ts, crc, _r = struct.unpack_from("<IIIHHQII", body, off)
        if fm != 0x46544752 or nbytes > len(body) - off:   # "RGTF"
            return False, "record %d bad at %d" % (nrec, off)
        if crc16(body[off:off + 24] + b"\0\0\0\0" + body[off + 28:off + nbytes]) != crc:
            return False, "record %d crc" % nrec
        off += nbytes
        nrec += 1
    return nrec > 0 and off == len(body), "records=%d arrays=%d tail=%d" % (nrec, arrays, len(body) - off)


def imu_stream(i, seconds=1.0):
    """Start a stream on IMU i, return (session, socket, samples in `seconds`)."""
    rc, st, e = ubus("regoggles.sensor", "sensor.stream.start", {"id": i, "odr_hz": 240, "duration": 0})
    if rc != 0 or not st:
        return None, None, "start rc=%d %s" % (rc, e)
    sk = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    sk.settimeout(1.0)
    sk.connect(st["uds_path"])
    n, t0 = 0, time.time()
    try:
        while time.time() - t0 < seconds:
            sk.recv(4096)
            n += 1
    except socket.timeout:
        pass
    return st, sk, n


def imu_socket_gone(sk, seconds=1.5):
    """True when the server closed the socket (EOF/reset) within `seconds`."""
    t0 = time.time()
    try:
        while time.time() - t0 < seconds:
            sk.settimeout(max(0.1, seconds - (time.time() - t0)))
            if not sk.recv(4096):
                return True
    except (socket.timeout, ConnectionResetError, OSError):
        pass
    return False


def cleanup():
    for cam in (0, 1):
        ubus("regoggles.camera", "camera.record.stop", {})
        ubus("regoggles.camera", "camera.stream.stop", {"cam": cam})
    ubus("regoggles.tof", "tof.record.stop", {})
    ubus("regoggles.tof", "tof.stop", {})
    ubus("regoggles.sensor", "sensor.record.stop", {})
    for slot in (1, 2):
        power(slot, "auto")


def main():
    global CAM1
    listener = events_start()
    try:
        cleanup()
        # without the module's camera (a broken cable) the camera-1 sections
        # are skipped, not failed; the IMU ones still run
        CAM1 = (cam_list().get(1) or {}).get("present") is True
        if not CAM1:
            print("note: camera-1 is not present — its sections are skipped")
        s1, s2 = slot_state(1).get("status"), slot_state(2).get("status")
        print("slots: 1=%s 2=%s" % (s1, s2))
        if s1 != "present_on":
            skip("slot 1", "module not seated/powered (%s) — seat it and reboot" % s1)
        else:
            slot1()
        if s2 != "present_on":
            skip("slot 2", "ToF module not seated/powered (%s)" % s2)
        else:
            slot2()
            cycles()
    finally:
        cleanup()
        listener.terminate()
    failed = [n for n, ok in RESULTS if not ok]
    print("\n%d/%d checks passed%s" % (len(RESULTS) - len(failed), len(RESULTS),
                                       "" if not failed else "; FAILED: " + ", ".join(failed)))
    return 0 if not failed else 1


def slot1_imu_live():
    section("slot 1 with a live IMU stream: the stream ends, identities survive")
    st, sk, n = imu_stream(1)
    check("IMU1 stream delivers before the cut", sk is not None and n > 50, n)
    power(1, "off")
    gone = imu_socket_gone(sk, 4) if sk else False
    check("IMU1 stream ends at the cut (socket closed)", gone)
    if st:
        rc, d, e = ubus("regoggles.sensor", "sensor.stream.stop", {"session_id": st.get("session_id")})
        check("IMU1 lease released (stream.stop → not found)", rc == 4, "rc=%d %s" % (rc, e or d))
    if sk:
        sk.close()
    power(1, "auto")
    events_wait("sys.module.1", lambda x: x.get("power") is True, 6)
    time.sleep(2.5)
    ok, got = imu_identity()
    check("IMU identities right after the cycle (live-stream case)", ok, got)
    st, sk, n = imu_stream(1)
    check("IMU1 streams again after power-up", sk is not None and n > 50, n)
    if st:
        ubus("regoggles.sensor", "sensor.stream.stop", {"session_id": st.get("session_id")})
    if sk:
        sk.close()


def slot1():
    section("slot 1 idle: power off → camera-1 and the module IMU gone; auto → everything back")
    lst = cam_list()
    if CAM1:
        check("camera-1 present before the cycle", (lst.get(1) or {}).get("present") is True, lst.get(1))
    else:
        skip("camera-1 present before the cycle", "camera-1 is not present (sensor absent)")
    ok, got = imu_identity()
    check("IMU identities right before the cycle (id0 = 0x6b, id1 = 0x6a)", ok, got)
    rc, _, _ = power(1, "off")
    check("sys.module.power slot 1 off", rc == 0)
    ev = events_wait("sys.module.1", lambda d: d.get("power") is False, 4)
    check("sys.module.1 event: power off", ev is not None, ev)
    lst = cam_list()
    check("camera-1 listed absent while slot 1 is off", (lst.get(1) or {}).get("present") is False, lst.get(1))
    check("camera-0 still present", (lst.get(0) or {}).get("present") is True, lst.get(0))
    rc, d, e = ubus("regoggles.camera", "camera.stream.start", {"cam": 1, "sinks": ["rtsp"]})
    check("camera-1 stream.start while off → 404", rc == 4, "rc=%d %s" % (rc, e or d))
    time.sleep(0.5)
    check("only imu-0 listed while slot 1 is off (module IMU gone)", imus() == [0], imus())
    rc, d, e = imu_read(1)
    check("sensor.imu.read imu-1 while off → 404", rc == 4, "rc=%d %s" % (rc, e or d))
    rc, d, e = imu_read(0)
    check("sensor.imu.read imu-0 still answers while slot 1 is off",
          rc == 0 and (d or {}).get("az") is not None, "rc=%d %s" % (rc, e or d))
    rc, _, _ = power(1, "auto")
    check("sys.module.power slot 1 auto", rc == 0)
    ev = events_wait("sys.module.1", lambda d: d.get("power") is True, 6)
    check("sys.module.1 event: power on", ev is not None, ev)
    time.sleep(2.5)
    ok, got = imu_identity()
    check("IMU identities right after the cycle", ok, got)
    if not CAM1:
        # the module's camera is absent (its cable): stream and record
        # sections would prove nothing — the IMU ones still do
        skip("camera-1 stream / record sections", "camera-1 is not present (sensor absent)")
        slot1_imu_live()
        return
    rc, d, e = ubus("regoggles.camera", "camera.stream.start", {"cam": 1, "sinks": ["rtsp"]})
    check("camera-1 stream.start after power-up", rc == 0, e or d)
    ok, c = frames_grow(1)
    check("camera-1 produces frames after power-up", ok, c)
    ubus("regoggles.camera", "camera.stream.stop", {"cam": 1})
    time.sleep(1.5)
    d = "%s/hp-%s" % (ROOT, time.strftime("%H%M%S"))
    os.makedirs(d, exist_ok=True)
    rc, r, e = ubus("regoggles.camera", "camera.record.start", {"cam": 1, "dir": d, "segment_s": 5})
    check("camera-1 record.start after power-up", rc == 0, e or r)
    ok, c = frames_grow(1)
    check("camera-1 record produces frames after power-up", ok, c)
    rc, r, e = ubus("regoggles.camera", "camera.record.stop", {})
    check("record.stop", rc == 0, e or r)
    time.sleep(1.5)

    section("slot 1 while camera-2 streams: stream ends with a reason, nothing respawns, restart works")
    events_clear()
    rc, d, e = ubus("regoggles.camera", "camera.stream.start", {"cam": 1, "sinks": ["rtsp"]})
    ok, c = frames_grow(1)
    check("camera-1 streaming before the cut", rc == 0 and ok, c)
    power(1, "off")
    ev = events_wait("camera.stream.down", lambda x: x.get("cam") == 1 and x.get("reason") == "module-power-off", 6)
    check("camera.stream.down {cam:1, reason: module-power-off}", ev is not None, ev)
    c, _ = cam_status(1)
    check("camera-1 no longer active after the cut", c.get("active") is False, c)
    time.sleep(5)
    c, _ = cam_status(1)
    check("camera-1 not respawned while the rail is down (5 s)", c.get("active") is False, c)
    rc, d, e = ubus("regoggles.camera", "camera.stream.start", {"cam": 1, "sinks": ["rtsp"]})
    check("camera-1 stream.start while off → 404 (no doomed process)", rc == 4, "rc=%d %s" % (rc, e or d))
    power(1, "auto")
    events_wait("sys.module.1", lambda x: x.get("power") is True, 6)
    time.sleep(2)
    rc, d, e = ubus("regoggles.camera", "camera.stream.start", {"cam": 1, "sinks": ["rtsp"]})
    ok, c = frames_grow(1)
    check("camera-1 streams again after power-up", rc == 0 and ok, c)
    ubus("regoggles.camera", "camera.stream.stop", {"cam": 1})
    time.sleep(1.5)

    section("slot 1 while recording camera-2: record ends, a new one works")
    events_clear()
    d = "%s/hp-%s" % (ROOT, time.strftime("%H%M%S"))
    os.makedirs(d, exist_ok=True)
    rc, r, e = ubus("regoggles.camera", "camera.record.start", {"cam": 1, "dir": d, "segment_s": 5})
    ok, c = frames_grow(1)
    check("camera-1 recording before the cut", rc == 0 and ok, c)
    power(1, "off")
    ev = events_wait("camera.record.error", lambda x: True, 8)
    check("camera.record.error when the module loses power", ev is not None, ev)
    _, rec = cam_status(1)
    check("record inactive after the cut", rec.get("id") != r.get("record_id") and not rec.get("active", False), rec)
    time.sleep(1.5)   # the pipeline seals after SIGTERM
    mp4 = [f for f in os.listdir(d) if f.endswith(".mp4")] if os.path.isdir(d) else []
    check("recorded segment sealed (non-empty .mp4 left behind)",
          bool(mp4) and all(os.path.getsize(os.path.join(d, f)) > 0 for f in mp4), mp4)
    power(1, "auto")
    events_wait("sys.module.1", lambda x: x.get("power") is True, 6)
    time.sleep(2)
    d2 = d + "b"
    os.makedirs(d2, exist_ok=True)
    rc, r2, e = ubus("regoggles.camera", "camera.record.start", {"cam": 1, "dir": d2, "segment_s": 5})
    ok, c = frames_grow(1, wait=40)   # a cold camera-2 start may need up to three processes
    check("camera-1 records again after power-up", rc == 0 and ok, c)
    ubus("regoggles.camera", "camera.record.stop", {})
    time.sleep(1.5)
    slot1_imu_live()


def slot2():
    if tof_status().get("present") is False:
        section("slot 2 (ToF)")
        skip("slot 2 ToF", "no ToF seated (IO extension module or nothing)")
        return
    section("slot 2 (ToF): stream ends with a reason, record stays valid, restart works")
    events_clear()
    rc, d, e = ubus("regoggles.tof", "tof.start", {})
    ok, s = tof_frames_grow()
    check("tof.start before the cut", rc == 0 and ok, s)
    power(2, "off")
    ev = events_wait("tof.state", lambda x: x.get("state") == "idle" and x.get("reason") == "module-power-off", 6)
    check("tof.state idle with reason module-power-off", ev is not None, ev)
    rc, d, e = ubus("regoggles.tof", "tof.start", {})
    check("tof.start while off → refused (409 E_STATE)", rc != 0 and "No response" in (e or ""), "rc=%d %s" % (rc, e or d))
    power(2, "auto")
    time.sleep(3)
    rc, d, e = ubus("regoggles.tof", "tof.start", {})
    ok, s = tof_frames_grow()
    check("tof.start after power-up produces frames", rc == 0 and ok, s)
    ubus("regoggles.tof", "tof.stop", {})
    time.sleep(1.5)
    events_clear()
    d0 = "%s/hp-tof-%s" % (ROOT, time.strftime("%H%M%S"))
    os.makedirs(d0, exist_ok=True)
    rc, r, e = ubus("regoggles.tof", "tof.record.start", {"dir": d0, "arrays": "depth+amp", "hz": 15})
    time.sleep(5)
    s = tof_status()
    check("tof.record.start before the cut", rc == 0 and s.get("record", {}).get("active") and s["record"]["frames"] > 20, s.get("record"))
    power(2, "off")
    ev = events_wait("tof.state", lambda x: x.get("state") == "idle" and x.get("reason") == "module-power-off", 6)
    check("tof.state idle (record case)", ev is not None, ev)
    rc, rs, e = ubus("regoggles.tof", "tof.record.status")
    check("tof.record.status inactive after the cut", rc == 0 and not (rs or {}).get("active"), rs)
    ok, why = rgtof_valid(os.path.join(d0, "tof.rgtof"))
    check("tof.rgtof recorded across the cut is valid", ok, why)
    power(2, "auto")
    time.sleep(3)
    d1 = d0 + "b"
    os.makedirs(d1, exist_ok=True)
    rc, r, e = ubus("regoggles.tof", "tof.record.start", {"dir": d1, "arrays": "depth+amp", "hz": 15})
    time.sleep(5)
    s = tof_status()
    check("tof.record.start after power-up records frames", rc == 0 and s.get("record", {}).get("frames", 0) > 20, s.get("record"))
    rc, r, e = ubus("regoggles.tof", "tof.record.stop", {})
    check("tof.record.stop", rc == 0, e or r)
    ok, why = rgtof_valid(r.get("file", "")) if r and r.get("file") else (False, r)
    check("tof.rgtof after power-up is valid", ok, why)


def cycles():
    section("%d quick off/auto cycles on both slots, then everything works" % CYCLES)
    for i in range(CYCLES):
        power(1, "off")
        power(2, "off")
        time.sleep(2)
        power(1, "auto")
        power(2, "auto")
        time.sleep(3)
    ok, got = imu_identity()
    check("IMU identities right after %d cycles" % CYCLES, ok, got)
    if CAM1:
        rc, d, e = ubus("regoggles.camera", "camera.stream.start", {"cam": 1, "sinks": ["rtsp"]})
        ok, c = frames_grow(1)
        check("camera-1 streams after %d cycles" % CYCLES, rc == 0 and ok, c)
        ubus("regoggles.camera", "camera.stream.stop", {"cam": 1})
    else:
        skip("camera-1 after %d cycles" % CYCLES, "camera-1 is not present (sensor absent)")
    rc, d, e = ubus("regoggles.tof", "tof.start", {})
    ok, s = tof_frames_grow()
    check("tof streams after %d cycles" % CYCLES, rc == 0 and ok, s.get("state"))
    ubus("regoggles.tof", "tof.stop", {})
    check("slots back to present_on", slot_state(1).get("status") == "present_on" and slot_state(2).get("status") == "present_on",
          "%s %s" % (slot_state(1).get("status"), slot_state(2).get("status")))


if __name__ == "__main__":
    sys.exit(main())
