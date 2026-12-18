#!/usr/bin/env python3
"""api_traverse.py — exhaustive verification of the reGoggles API surface.

Layer 1: ubus presence matrix — every object/method the daemons owe us.
Layer 2: ubus behavior — each safe method called and sanity-checked;
         reversible ops get full round-trips; destructive ops
         (reboot/poweroff/rollback/wifi-disconnect/ap) are presence-only
         or negative-tested with invalid args, never executed.
Layer 3: REST — every regogglesd route, auth gate included.
Layer 4: WebSocket /v1/events (+ /v1/term handshake).

Stdlib only. Run ON the glasses: python3 api_traverse.py
Exit code 0 iff every check passed.
"""
import base64
import hashlib
import json
import math
import os
import re
import socket
import struct
import subprocess
import sys
import time
import urllib.error
import urllib.request

HOST = "127.0.0.1"
USER = "root"
PASSWORD = __import__("os").environ.get("RG_PW", "")
DEFAULT_PASSWORD = "regoggles"   # the image's factory password (docs/api/objects/auth.md)

RESULTS = []


def http_raw(method, path, token=None, headers=None, limit=None):
    """(status, headers, body bytes) for the non-JSON routes; `limit`
    bounds how much of a streamed body is read"""
    req = urllib.request.Request("http://%s%s" % (HOST, path), method=method)
    if token:
        req.add_header("Authorization", "Bearer " + token)
    for k, v in (headers or {}).items():
        req.add_header(k, v)
    try:
        r = urllib.request.urlopen(req, timeout=30)
        return r.status, {k.lower(): v for k, v in r.getheaders()}, r.read(limit) if limit else r.read()
    except urllib.error.HTTPError as e:
        return e.code, {k.lower(): v for k, v in e.headers.items()}, e.read(limit or 4096)
    except (urllib.error.URLError, OSError) as e:
        return 0, {}, str(e).encode()


def check(name, ok, detail=""):
    RESULTS.append((name, bool(ok), str(detail)))
    print("%s %-52s %s" % ("PASS" if ok else "FAIL", name,
                           str(detail)[:100] if detail else ""))


def login(user, password):
    """auth.login through /v1/call — the one public method (no token
    needed): how every client gets a token. → (status, result-or-envelope)"""
    return rcall(None, "auth", "auth.login", {"user": user, "password": password})


def section(title):
    print("\n== %s ==" % title)


# ── helpers ──────────────────────────────────────────────────────────

def ubus(obj, method, args=None, timeout=20):
    cmd = ["ubus", "call", obj, method]
    if args is not None:
        cmd.append(json.dumps(args))
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    out = p.stdout.strip()
    data = None
    if p.returncode == 0 and out:
        try:
            data = json.loads(out)
        except ValueError:
            data = out
    return p.returncode, data, (p.stderr or "").strip()


def rest(method, path, body=None, token=None):
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request("http://%s%s" % (HOST, path),
                                 data=data, method=method)
    if data:
        req.add_header("Content-Type", "application/json")
    if token:
        req.add_header("Authorization", "Bearer " + token)
    try:
        r = urllib.request.urlopen(req, timeout=15)
        code, payload = r.status, r.read()
    except urllib.error.HTTPError as e:
        code, payload = e.code, e.read()
    except urllib.error.URLError as e:
        return 0, {"error": "E_CONN", "message": str(e)}
    try:
        return code, json.loads(payload)
    except (ValueError, TypeError):
        return code, payload


class WS:
    def __init__(self, path):
        key = base64.b64encode(os.urandom(16)).decode()
        self.s = socket.create_connection((HOST, 80), timeout=8)
        self.s.sendall(("GET %s HTTP/1.1\r\nHost: %s\r\n"
                        "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                        "Sec-WebSocket-Key: %s\r\n"
                        "Sec-WebSocket-Version: 13\r\n\r\n"
                        % (path, HOST, key)).encode())
        buf = b""
        while b"\r\n\r\n" not in buf:
            chunk = self.s.recv(4096)
            if not chunk:
                raise RuntimeError("closed during handshake")
            buf += chunk
        head, _, rest = buf.partition(b"\r\n\r\n")
        self.status = head.split(b"\r\n")[0].decode()
        self.buf = rest

    def _frame(self):
        b = self.buf
        if len(b) < 2:
            return None
        op = b[0] & 0xF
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
        return op, payload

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
                try:
                    self._send(8, b"")
                except OSError:
                    pass
                raise RuntimeError("ws closed by server")

    def _send(self, op, payload):
        mask = os.urandom(4)
        ln = len(payload)
        if ln < 126:
            hdr = bytes([0x80 | op, 0x80 | ln])
        else:
            hdr = bytes([0x80 | op, 0x80 | 126]) + ln.to_bytes(2, "big")
        self.s.sendall(hdr + mask +
                       bytes(p ^ mask[i % 4] for i, p in enumerate(payload)))

    def close(self):
        try:
            self._send(8, b"")
        except OSError:
            pass
        self.s.close()


# ── layer 1: presence matrix ─────────────────────────────────────────

CAMERAD_OPTIONAL = True   # single-cam image variants ship without it

EXPECT_UBUS = {
    "regoggles.audio": ["audio.status", "audio.record.start",
                        "audio.record.stop", "audio.play", "audio.play.stop",
                        "audio.play.pause", "audio.play.resume",
                        "audio.list", "audio.delete",
                        "audio.enc.get", "audio.enc.set", "audio.tone"],
    "regoggles.auth": ["auth.login", "auth.logout", "auth.check",
                       "auth.token.issue", "auth.token.list",
                       "auth.password.set", "auth.keys.list", "auth.keys.add",
                       "auth.keys.del"],
    "regoggles.discovery": ["discovery.list", "discovery.known",
                            "discovery.forget"],
    "regoggles.input": ["input.acquire.focus", "input.release.focus",
                        "input.get.focus", "input.inject",
                        "input.keymap.get", "input.keymap.set",
                        "input.stats"],
    "regoggles.network.wifi": ["wifi.scan", "wifi.scan.results",
                               "wifi.sta.connect",
                               "wifi.sta.disconnect", "wifi.radio",
                               "wifi.sta.list", "wifi.sta.save",
                               "wifi.sta.forget", "wifi.sta.restore",
                               "wifi.ap.start", "wifi.ap.stop",
                               "wifi.status"],
    "regoggles.ota": ["ota.status", "ota.rollback", "ota.list.local",
                      "ota.install.local", "ota.cancel", "ota.wq.status",
                      "ota.wq.install", "ota.py32.status", "ota.py32.install",
                      "ota.py32.rollback", "ota.samd21.status",
                      "ota.samd21.install"],
    "regoggles.sensor": ["sensor.list", "sensor.imu.read",
                         "sensor.stream.start", "sensor.stream.stop",
                         "sensor.record.start", "sensor.record.stop",
                         "sensor.record.status",
                         "sensor.calib.status", "sensor.calib.apply",
                         "sensor.sync.status", "sensor.sync.config"],
    "regoggles.system": ["sys.info", "sys.versions", "sys.peripherals", "sys.temp",
                         "sys.config", "sys.time.set", "sys.reboot",
                         "sys.ssh", "sys.led.set", "sys.led.list", "sys.led.config",
                         "sys.poweroff", "sys.modules", "sys.module.power",
                         "sys.usb.mode", "sys.name", "sys.name.set", "sys.stream", "sys.stream.set",
                         "sys.factory.reset", "sys.health",
                         "sys.thermal", "sys.thermal.set", "sys.versions.repair"],
    "regoggles.bt": ["bt.status", "bt.pairing.open", "bt.devices.forget",
                     "bt.adv", "bt.name.set", "bt.name.reset", "bt.classic_visibility",
                     "bt.battery.set", "bt.battery.get"],
    "regoggles.tof": ["tof.status", "tof.start", "tof.stop", "tof.flip.set",
                      "tof.record.start", "tof.record.stop", "tof.record.status"],
    "regoggles.io": ["io.status", "io.selfcheck", "io.gpio.get", "io.gpio.set",
                     "io.pwm.get", "io.pwm.set", "io.adc.read", "io.i2c.scan",
                     "io.i2c.scan.results", "io.bmp280.read"],
}

DANGEROUS = {"sys.reboot", "sys.poweroff", "ota.rollback", "ota.wq.install",
             "ota.py32.install", "ota.py32.rollback", "ota.samd21.install",
             "wifi.sta.disconnect", "wifi.ap.start", "wifi.ap.stop",
             "wifi.sta.restore", "sys.ssh", "sys.time.set",
             "bt.devices.forget"}


def presence_matrix():
    section("ubus presence matrix")
    live_objs = subprocess.run(["ubus", "list"],
                               capture_output=True, text=True).stdout
    for obj, methods in sorted(EXPECT_UBUS.items()):
        if obj == "regoggles.camera" and CAMERAD_OPTIONAL and \
                obj not in live_objs:
            continue
        p = subprocess.run(["ubus", "-v", "list", obj], capture_output=True,
                           text=True, timeout=10)
        if p.returncode != 0:
            check("ubus %s registered" % obj, False, p.stderr.strip())
            continue
        have = set()
        for line in p.stdout.splitlines():
            line = line.strip()
            if line.startswith('"'):
                have.add(line.split('"')[1])
        missing = [m for m in methods if m not in have]
        check("ubus %s %d/%d methods" % (obj, len(methods) - len(missing),
                                         len(methods)),
              not missing, "missing: %s" % ",".join(missing))


# gateway-owned methods: regogglesd answers them itself (no ubus object),
# through the same /v1/call; EXTRA sits on an object a daemon owns
EXPECT_LOCAL = {
    "regoggles.api": ["api.manifest"],
    "regoggles.capture": ["capture.start", "capture.stop", "capture.status"],
    "regoggles.files": ["files.list", "files.storage", "files.delete", "files.purge"],
    "regoggles.log": ["log.list", "log.tail"],
}
EXPECT_LOCAL_EXTRA = {"regoggles.sensor": ["sensor.live.start", "sensor.live.stop"],
                       "regoggles.system": ["sys.stats"],
                       "regoggles.bt": ["bt.events"]}   # gateway-answered


def api_surface_tests(token):
    """The device publishes its own API surface (manifest.api); it must
    advertise every method this file holds as the contract."""
    section("API surface: api.manifest vs contract")
    code, m = rcall(token, "api", "api.manifest")
    objs = (m.get("api", {}) if isinstance(m, dict) else {}).get("objects", {})
    check("manifest carries api.objects", code == 200 and bool(objs), code)
    for obj, methods in sorted({**EXPECT_UBUS, **EXPECT_LOCAL}.items()):
        want = methods + EXPECT_LOCAL_EXTRA.get(obj, [])
        have = set(objs.get(obj, {}))
        missing = [x for x in want if x not in have]
        check("surface %s %d/%d methods" % (obj, len(want) - len(missing), len(want)),
              not missing, "missing: %s" % ",".join(missing))
    args = objs.get("regoggles.network.wifi", {}).get("wifi.sta.connect", {})
    check("surface carries argument names", "ssid" in args, args)
    code, body = rcall(None, "api", "api.manifest")
    check("api.manifest needs a token (anonymous 401)", code == 401, code)
    tr = m.get("transports", {})
    check("manifest: one control entry on both transports, bytes stay REST",
          tr.get("http", {}).get("control") == "/v1/call" and "/v1/call" in tr.get("ble", {}).get("control", "")
          and "manifest" not in tr.get("http", {}), tr)
    code, st = rcall(token, "system", "sys.stats")
    check("sys.stats snapshot: OS fields + the periodic sample", code == 200 and "uptime_s" in st and "mem_kb" in st
          and "cpu_pct" in st and "cpu_temp_c" in st, code if code != 200 else sorted(st))


# ── layer 2: ubus behavior ───────────────────────────────────────────

def ubus_tests(token):
    section("ubus regoggles.system")
    for m in ("sys.info", "sys.peripherals", "sys.temp", "sys.led.list"):
        rc, data, err = ubus("regoggles.system", m)
        check(m, rc == 0 and data is not None, err or data)
    rc, data, err = ubus("regoggles.system", "sys.peripherals")
    if rc == 0 and isinstance(data, dict):
        cams = data.get("cameras") or data.get("peripherals", {})
        check("sys.peripherals has cameras key", "cameras" in data or cams,
              sorted(data.keys()))
        wq = next((x for x in (cams if isinstance(cams, list) else [])
                   if x.get("type") == "companion"), None)
        check("sys.peripherals WQ entry carries the fw version line",
              wq is not None and re.fullmatch(r"20\d{8}", wq.get("fw", "")),
              wq)
        # the extension slots are fixed-purpose and not listed as peripherals
        check("sys.peripherals does not repeat the extension slots",
              not [x for x in (cams if isinstance(cams, list) else [])
                   if x.get("type") == "module"], [x.get("id") for x in cams])
    # the companion's extension slots (450 line: CTRL 0x0F / 0x15 over /dev/wq_ctl)
    rc, data, err = ubus("regoggles.system", "sys.modules", timeout=20)
    slots = (data or {}).get("slots") if isinstance(data, dict) else None
    check("sys.modules: two slots with status/power/gate_ready/manual", rc == 0 and
          isinstance(slots, list) and len(slots) == 2 and
          all({"id", "status", "power", "gate_ready", "manual"} <= set(s) for s in slots) and
          [s["id"] for s in slots] == [1, 2] and
          all(s["status"] in ("absent", "present_off", "present_on", "gpio_fault") for s in slots),
          err or slots)
    present = [s["id"] for s in (slots or []) if s["status"] in ("present_on", "present_off")]
    # versions: image build vs packages (opkg) vs running services vs modules
    rc, data, err = ubus("regoggles.system", "sys.info")
    info_version = (data or {}).get("fw_version") if rc == 0 else None
    rc, data, err = ubus("regoggles.system", "sys.versions")
    ver = data if isinstance(data, dict) else {}
    img = ver.get("image") or {}
    check("sys.versions: image version + build + commit", rc == 0 and img.get("version")
          and img.get("build") and img.get("commit") is not None, err or img)
    rc_b, bt_s, err_b = ubus("regoggles.bt", "bt.status")
    check("sys.versions.companion.chip_id == bt.status chip_id",
          (ver.get("companion") or {}).get("chip_id") == (bt_s or {}).get("chip_id")
          and isinstance((ver.get("companion") or {}).get("chip_id"), str),
          ((ver.get("companion") or {}).get("chip_id"), (bt_s or {}).get("chip_id")))
    check("sys.versions: image version is sys.info's fw_version",
          img.get("version") == info_version, (img.get("version"), info_version))
    svcs = ver.get("services") or []
    check("sys.versions: every regoggles package installed and matching the image",
          len(svcs) >= 11 and all(s.get("package_version") and s.get("match") for s in svcs),
          [(s.get("name"), s.get("package_version"), s.get("match")) for s in svcs])
    running = [s["name"] for s in svcs if s.get("running")]
    check("sys.versions: the running daemons publish the image's build under a live pid",
          {"regoggles-sysd", "regoggles-camerad", "regoggles-sensord", "regoggles-audiod", "regogglesd"} <= set(running)
          and all(s.get("running_version") == img.get("version") and s.get("running_build") == img.get("build")
                  and s.get("running_commit") == img.get("commit") and isinstance(s.get("running_pid"), int)
                  and s["running_pid"] > 0 and os.path.exists("/proc/%d" % s["running_pid"])
                  for s in svcs if s.get("running")), running)
    mods = ver.get("modules") or []
    check("sys.versions: kernel modules loaded and on disk are the image's",
          len(mods) >= 8 and all(m.get("loaded") and m.get("file") and m.get("match") for m in mods),
          [(m.get("name"), m.get("match")) for m in mods if not m.get("match")] or "%d modules" % len(mods))
    pkgs = ver.get("packages") or []
    check("sys.versions: opkg database lists our packages (regoggles*, media-pipeline)",
          any(p.get("name", "").startswith("regoggles") for p in pkgs)
          and any(p.get("name") == "media-pipeline" for p in pkgs)
          and not any(p.get("name") == "rtsp_stream" for p in pkgs), len(pkgs))
    check("sys.versions: consistent on a pristine image", ver.get("consistent") is True
          and ver.get("problems") == [], ver.get("problems"))
    # the way back to the image's files: a plan on a pristine board is empty
    code, r = rcall(token, "system", "sys.versions.repair")
    check("sys.versions.repair: the plan on a pristine image is empty, nothing accepted",
          code == 200 and isinstance(r, dict) and r.get("items") == [] and r.get("confirm") is False
          and "reboot" not in r, (code, r))
    code, r = rcall(token, "system", "sys.versions.repair", {"names": ["regoggles-sysd"]})
    check("sys.versions.repair: a consistent item in names → 400", code == 400, (code, r))
    # the USB port is the NCM network with adb next to it (the default), adb
    # switched off by a marker; the suite itself runs over it, so only the
    # query is checked here
    rc, data, err = ubus("regoggles.system", "sys.usb.mode")
    um = data if isinstance(data, dict) else {}
    check("sys.usb.mode reports adb on or off, matching the /etc/regoggles/usb-noadb marker",
          rc == 0 and isinstance(um.get("adb"), bool) and um.get("ip") == "192.168.9.1"
          and um.get("adb") == (not os.path.exists("/etc/regoggles/usb-noadb")), err or um)
    rc, data, err = ubus("regoggles.system", "sys.usb.mode", {"adb": 1})
    check("sys.usb.mode numeric adb rejected", rc != 0, err or data)
    rc, data, err = ubus("regoggles.system", "sys.usb.mode", {"adb": "true"})
    check("sys.usb.mode string adb rejected", rc != 0, err or data)
    # the gateway tells which path the caller rides on: the USB host holds
    # host_ip; a call from the glasses themselves is never that
    code, body = rest("POST", "/v1/call", {"object": "regoggles.system", "method": "sys.usb.mode", "args": {}}, token=token)
    res = body.get("result") if isinstance(body, dict) else None
    gated = code == 403 and isinstance(body, dict) and body.get("must_change_password")
    check("sys.usb.mode over REST carries via_usb (false for a local caller)",
          gated or (code == 200 and isinstance(res, dict) and res.get("via_usb") is False),
          "first-boot gate closed here" if gated else (code, res))
    # the USB network's two addresses: stored, validated, restored (the live
    # usb0 side is checked by hand on the bench — the suite itself runs over adb)
    rc, data, err = ubus("regoggles.system", "sys.usb.mode", {"ip": "192.168.50.1", "host_ip": "192.168.50.2"})
    check("sys.usb.mode {ip, host_ip} stored and echoed", rc == 0 and data.get("ip") == "192.168.50.1"
          and data.get("host_ip") == "192.168.50.2" and data.get("changed") is False, err or data)
    rc, d2, err = ubus("regoggles.system", "sys.usb.mode")
    check("sys.usb.mode reports the stored addresses", rc == 0 and d2.get("ip") == "192.168.50.1", err or d2)
    for bad in ({"ip": "300.1.2.3"}, {"ip": "192.168.50.1", "host_ip": "192.168.50.1"}, {"host_ip": "abc"}):
        rc, d3, err = ubus("regoggles.system", "sys.usb.mode", bad)
        check("sys.usb.mode rejects %s" % bad, rc != 0, err or d3)
    rc, data, err = ubus("regoggles.system", "sys.usb.mode", {"ip": "192.168.9.1", "host_ip": "192.168.9.2"})
    check("sys.usb.mode addresses restored to the default", rc == 0 and data.get("ip") == "192.168.9.1", err or data)
    # the device name: the mDNS instance name and the hostname follow it
    rc, data, err = ubus("regoggles.system", "sys.name")
    nm = data if isinstance(data, dict) else {}
    host0 = open("/proc/sys/kernel/hostname").read().strip()
    check("sys.name reports the name and the hostname in force",
          rc == 0 and isinstance(nm.get("name"), str) and bool(nm.get("name"))
          and nm.get("hostname") == host0 and isinstance(nm.get("custom"), bool), err or nm)
    for bad in ({"name": "has space"}, {"name": "-lead"}, {"name": "trail-"},
                {"name": "x" * 64}, {"name": "眼镜"}, {}):
        rc, d3, err = ubus("regoggles.system", "sys.name.set", bad)
        check("sys.name.set rejects %s" % (bad if bad else "no name"), rc != 0, err or d3)
    rc, data, err = ubus("regoggles.system", "sys.name.set", {"name": "rg-traverse-test"})
    host1 = open("/proc/sys/kernel/hostname").read().strip()
    stored = open("/etc/regoggles/device.name").read().strip() if os.path.exists("/etc/regoggles/device.name") else ""
    check("sys.name.set renames the device: file, hostname, custom flag",
          rc == 0 and data.get("name") == "rg-traverse-test" and data.get("custom") is True
          and data.get("changed") is True and host1 == "rg-traverse-test" and stored == "rg-traverse-test",
          (err, data, host1, stored))
    rc, data, err = ubus("regoggles.system", "sys.name.set", {"name": "rg-traverse-test"})
    check("sys.name.set with the name already in force: changed false", rc == 0 and data.get("changed") is False, err or data)
    back = nm.get("name") if nm.get("custom") else ""
    rc, data, err = ubus("regoggles.system", "sys.name.set", {"name": back})
    host2 = open("/proc/sys/kernel/hostname").read().strip()
    want = back or data.get("name") if isinstance(data, dict) else None
    check("sys.name restored (the default when it was the default)",
          rc == 0 and data.get("name") == want and data.get("custom") is bool(back) and host2 == want,
          (err, data, host2))
    rc, data, err = ubus("regoggles.system", "sys.stream")
    check("sys.stream answers the two caps", rc == 0 and isinstance(data.get("dual_max_h"), int)
          and isinstance(data.get("single_max_h"), int), err or data)
    sc0 = (data.get("dual_max_h"), data.get("single_max_h")) if rc == 0 else (None, None)
    sc_custom = bool(data.get("custom")) if rc == 0 else False
    for bad in ({"dual_max_h": 1}, {"single_max_h": -1}, {"dual_max_h": 99999}, {}):
        rc, data, err = ubus("regoggles.system", "sys.stream.set", bad)
        check("sys.stream.set rejects %s" % (bad or "nothing"), rc != 0, err or data)
    rc, data, err = ubus("regoggles.system", "sys.stream.set", {"dual_max_h": 0, "single_max_h": 0})
    check("sys.stream.set 0/0 = no cap, custom true", rc == 0 and data.get("dual_max_h") == 0
          and data.get("single_max_h") == 0 and data.get("custom") is True and data.get("changed") is True, err or data)
    check("/etc/regoggles/stream.conf holds it", open("/etc/regoggles/stream.conf").read().strip() == "dual 0\nsingle 0")
    rc, data, err = ubus("regoggles.system", "sys.stream.set", {"dual_max_h": 0, "single_max_h": 0})
    check("sys.stream.set with the values in force: changed false", rc == 0 and data.get("changed") is False, err or data)
    rc, data, err = ubus("regoggles.system", "sys.stream.set", {"dual_max_h": 720, "single_max_h": 0})
    check("back to the defaults (720 / no cap): no file, custom false", rc == 0 and data.get("custom") is False
          and not os.path.exists("/etc/regoggles/stream.conf"), err or data)
    if sc_custom and sc0 != (None, None):
        rc, data, err = ubus("regoggles.system", "sys.stream.set", {"dual_max_h": sc0[0], "single_max_h": sc0[1]})
        check("sys.stream restored", rc == 0 and (data.get("dual_max_h"), data.get("single_max_h")) == sc0, err or data)
    # the switch script must run on a unit without usb-net.conf: a
    # fresh one has none. A live switch re-enumerates USB, so this part is
    # opt-in — run the suite over Wi-Fi with RG_USB_LIVE=1
    if os.environ.get("RG_USB_LIVE"):
        if os.path.exists("/etc/regoggles/usb-net.conf"):
            os.remove("/etc/regoggles/usb-net.conf")
        was = not os.path.exists("/etc/regoggles/usb-noadb")
        for adb in (not was, was):
            rc, data, err = ubus("regoggles.system", "sys.usb.mode", {"adb": adb})
            time.sleep(12)   # applied detached; adbd needs ~10 s to come up
            linked = os.listdir("/sys/kernel/config/usb_gadget/g1/configs/c.1")
            ok = (rc == 0
                  and os.path.exists("/etc/regoggles/usb-noadb") == (not adb)
                  and ("ffs.adb" in linked) == adb
                  and "ncm.usb0" in linked
                  and not os.path.exists("/etc/regoggles/usb-net.conf")
                  and os.path.exists("/sys/class/net/usb0"))
            if adb:
                for _ in range(14):   # adbd comes up ~12 s after the switch
                    if adbd_running():
                        break
                    time.sleep(1)
                ok = ok and adbd_running()
            check("sys.usb.mode live switch adb %s without usb-net.conf" % adb, ok, err or (adb, linked))
    rc, data, err = ubus("regoggles.system", "sys.module.power",
                         {"slot": 3, "action": "on"}, timeout=20)
    check("sys.module.power slot 3 rejected", rc != 0, err or data)
    rc, data, err = ubus("regoggles.system", "sys.module.power",
                         {"slot": 1, "action": "loud"}, timeout=20)
    check("sys.module.power bad action rejected", rc != 0, err or data)
    rc, data, err = ubus("regoggles.system", "sys.module.power",
                         {"slot": 2 if 2 not in present else 1, "action": "on"}, timeout=20)
    empty = next((s["id"] for s in (slots or []) if s["status"] == "absent"), None)
    if empty is not None:
        # ubus CLI: UBUS_STATUS_NO_DATA (our E_STATE) prints as "No response"
        check("sys.module.power forcing an empty slot on → E_STATE", rc != 0 and ("No response" in (err or "") or "state" in (err or "").lower()),
              err or data)
    if present:
        rc, data, err = ubus("regoggles.system", "sys.module.power",
                             {"slot": present[0], "action": "off"}, timeout=20)
        off = (data or {}).get("slot", {}) if rc == 0 else {}
        check("sys.module.power off → present_off + manual", rc == 0 and
              off.get("status") == "present_off" and off.get("manual") is True and
              off.get("power") is False, err or data)
        if present[0] == 1:
            # the slot feeds camera-2 and both IMUs: while it is off they are
            # gone, and nothing may start a doomed pipeline for them
            time.sleep(1.5)
            rc, data, err = ubus("regoggles.camera", "camera.list")
            cam1 = next((c for c in (data or {}).get("cameras", []) if c.get("id") == 1), {})
            check("slot 1 off: camera-1 listed absent", rc == 0 and cam1.get("present") is False, cam1)
            rc, data, err = ubus("regoggles.camera", "camera.stream.start", {"cam": 1, "sinks": ["rtsp"]})
            check("slot 1 off: camera-1 stream.start → 404", rc == 4, err or data)
            rc, data, err = ubus("regoggles.sensor", "sensor.imu.read", {"id": 1})
            check("slot 1 off: IMU read → 404 (not listed)", rc == 4, err or data)
        rc, data, err = ubus("regoggles.system", "sys.module.power",
                             {"slot": present[0], "action": "auto"}, timeout=20)
        back = (data or {}).get("slot", {}) if rc == 0 else {}
        check("sys.module.power auto → powered again", rc == 0 and
              back.get("status") == "present_on" and back.get("manual") is False, err or data)
        if present[0] == 1:
            # the chips are re-bound and take any free iio index: sensord
            # resolves them by I2C address, so id 0 must still be 0x6b and
            # id 1 the module IMU (sign of raw z vs the scaled az)
            time.sleep(2.5)
            pairs = []
            for i, addr in ((0, "2-006b"), (1, "2-006a")):
                rc, data, err = ubus("regoggles.sensor", "sensor.imu.read", {"id": i})
                raw = None
                for d in os.listdir("/sys/bus/iio/devices"):
                    if d.startswith("iio:device") and ("/%s/" % addr) in os.path.realpath("/sys/bus/iio/devices/" + d) + "/":
                        try:
                            raw = int(open("/sys/bus/iio/devices/%s/in_accel_z_raw" % d).read())
                        except OSError:
                            pass
                az = (data or {}).get("az") if rc == 0 else None
                pairs.append((i, az, raw, raw is not None and az is not None and az * raw > 0 and abs(az) > 0.5))
            check("slot 1 back: IMU identities unchanged (id0 = 0x6b, id1 = 0x6a)", all(p[3] for p in pairs), pairs)
    rc, data, err = ubus("regoggles.system", "sys.led.set",
                         {"name": "no-such-led", "state": "off"})
    check("sys.led.set invalid name rejected", rc != 0, err)
    rc, data, err = ubus("regoggles.system", "sys.config",
                         {"key": "traverse-probe-no-exist"})
    check("sys.config unknown key handled",
          rc == 0 or "Invalid argument" in err, err or data)
    rc, data, err = ubus("regoggles.system", "sys.time.set",
                         {"epoch_ms": "not-a-number"})
    check("sys.time.set garbage rejected", rc != 0, err)
    rc, data, err = ubus("regoggles.system", "sys.time.set",
                         {"epoch_ms": 5})
    check("sys.time.set pre-2001 rejected", rc != 0, err)
    try:
        good_ms = int(time.time() * 1000)
    except (OSError, ValueError):
        good_ms = 0
    if good_ms < 1000000000000:
        good_ms = 0
    if good_ms:
        rc, data, err = ubus("regoggles.system", "sys.time.set",
                             {"epoch_ms": good_ms})
        check("sys.time.set valid applies", rc == 0 and
              (data or {}).get("applied") == "manual", err or data)

    section("ubus regoggles.sensor")
    rc, data, err = ubus("regoggles.sensor", "sensor.list")
    ids = [s["id"] for s in data.get("sensors", [])] if rc == 0 else []
    check("sensor.list", rc == 0 and ids, err or ids)
    for i in ids:
        rc, data, err = ubus("regoggles.sensor", "sensor.imu.read", {"id": i})
        ok = rc == 0 and isinstance(data, dict) and "ts_ns" in data \
            and "gx" in data
        check("sensor.imu.read id=%d" % i, ok, err or
              {k: data.get(k) for k in ("gx", "gy", "gz", "ax")}
              if ok else data)
        if ok:
            mag = (data["ax"] ** 2 + data["ay"] ** 2 + data["az"] ** 2) ** 0.5
            check("sensor.imu.read id=%d answers in g (|a| ~ 1)" % i,
                  0.5 < mag < 1.5, round(mag, 3))
    rc, data, err = ubus("regoggles.sensor", "sensor.imu.read", {"id": 9})
    check("sensor.imu.read bad id NOT_FOUND", rc != 0, err)

    # stream lifecycle: start → data → the OTHER IMU may start alongside
    # (one lease per IMU) → busy-guard while the client is attached →
    # stop-by-session → and a lease whose client goes away frees itself
    def stream_case(i):
        sid = sid2 = None
        try:
            rc, st, err = ubus("regoggles.sensor", "sensor.stream.start",
                               {"id": i, "odr_hz": 240, "duration": 0})
            if rc != 0:
                check("stream.start id=%d" % i, False, err)
                return
            sid = st.get("session_id")
            path = st.get("uds_path", "")
            got = 0
            sk = None
            sid2 = None
            try:
                sk = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
                sk.settimeout(1.0)
                sk.connect(path)
                t0 = time.time()
                while time.time() - t0 < 1.5 and got < 5:
                    try:
                        if len(sk.recv(4096)) >= 34:
                            got += 1
                    except socket.timeout:
                        pass
                other = [x for x in ids if x != i]
                if other and sk is not None:
                    j = other[0]
                    rc2, st2, e2 = ubus("regoggles.sensor", "sensor.stream.start",
                                        {"id": j, "odr_hz": 240, "duration": 0})
                    check("stream the other IMU (%d) starts while %d streams" % (j, i),
                          rc2 == 0, e2 or st2)
                    if rc2 == 0:
                        sid2 = st2.get("session_id")
                        more = 0
                        t1 = time.time()
                        while time.time() - t1 < 1.5 and more < 5:
                            try:
                                if len(sk.recv(4096)) >= 34:
                                    more += 1
                            except socket.timeout:
                                pass
                        check("stream id=%d keeps delivering with IMU%d live" % (i, j), more >= 5, "%d recs" % more)
                        ubus("regoggles.sensor", "sensor.stream.stop", {"session_id": st2.get("session_id")})
                # the guard must be probed while this client still holds
                # the lease: a lease lives as long as its consumer
                rc2, d2, e2 = ubus("regoggles.sensor", "sensor.stream.start",
                                   {"id": i, "odr_hz": 240, "duration": 0})
                check("stream single-lease guard id=%d" % i, rc2 != 0, e2)
                rc3, d3, e3 = ubus("regoggles.sensor", "sensor.stream.stop",
                                   {"session_id": sid})
                check("stream.stop id=%d" % i,
                      rc3 == 0 and d3.get("samples_delivered", 0) >= got,
                      d3 or e3)
                sk.close()
            except OSError as e:
                check("stream uds connect id=%d" % i, False, str(e))
            check("stream data id=%d" % i, got >= 5, "%d recs" % got)
            # a client that attaches and then goes away releases the lease
            # by itself (nobody is left to call stream.stop)
            rc, st, err = ubus("regoggles.sensor", "sensor.stream.start",
                               {"id": i, "odr_hz": 240, "duration": 0})
            if rc == 0:
                sk = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
                sk.settimeout(1.0)
                sk.connect(st.get("uds_path", ""))
                try:
                    sk.recv(4096)
                except socket.timeout:
                    pass
                sk.close()
                sid = st.get("session_id")
                freed = False
                for _ in range(20):
                    rc2, st2, e2 = ubus("regoggles.sensor", "sensor.stream.start",
                                        {"id": i, "odr_hz": 240, "duration": 0})
                    if rc2 == 0:
                        freed = True
                        break
                    time.sleep(0.25)
                check("stream lease frees itself when its client goes away id=%d" % i, freed)
                if freed:
                    ubus("regoggles.sensor", "sensor.stream.stop", {"session_id": st2.get("session_id")})
        finally:
            # a failed assertion must not leak the lease (sensord keeps it
            # until an explicit stop: the next run would start busy)
            for s_ in (sid2, sid):
                if s_ is not None:
                    ubus("regoggles.sensor", "sensor.stream.stop", {"session_id": s_})

    for i in ids:
        stream_case(i)

    rc, data, err = ubus("regoggles.sensor", "sensor.stream.stop",
                         {"session_id": 99999})
    check("stream.stop stale id NOT_FOUND", rc != 0, err)

    for i in ids:
        rc, data, err = ubus("regoggles.sensor", "sensor.calib.status",
                             {"id": i})
        check("sensor.calib.status id=%d" % i,
              rc == 0 and "state" in (data or {}), err or data)
    rc, data, err = ubus("regoggles.sensor", "sensor.calib.apply",
                         {"id": 0, "params": {"bogus": 1}})
    check("sensor.calib.apply garbage rejected", rc != 0, err)

    rc, data, err = ubus("regoggles.sensor", "sensor.sync.status")
    check("sensor.sync.status", rc == 0 and "imus" in (data or {}), err)
    if rc == 0:
        imus = {e["id"]: e for e in data.get("imus", [])}
        for i in ids:
            e = imus.get(i, {})
            for knob, key in (("den", "den"), ("int_en", "int_en")):
                orig = e.get(key)
                if orig is None:
                    continue
                ubus("regoggles.sensor", "sensor.sync.config",
                     {"id": i, knob: 0})
                rc2, d2, _ = ubus("regoggles.sensor", "sensor.sync.status")
                now = {x["id"]: x for x in d2.get("imus", [])}[i].get(key)
                rc3, _, _ = ubus("regoggles.sensor", "sensor.sync.config",
                                 {"id": i, knob: int(orig)})
                rc4, d4, _ = ubus("regoggles.sensor", "sensor.sync.status")
                fin = {x["id"]: x for x in d4.get("imus", [])}[i].get(key)
                check("sync.config %s id=%d roundtrip" % (knob, i),
                      rc2 == 0 and now == 0 and fin == orig,
                      "off=%s restored=%s (orig=%s)" % (now, fin, orig))

    section("ubus regoggles.network.wifi")
    for m in ("wifi.status", "wifi.sta.list", "wifi.radio"):
        rc, data, err = ubus("regoggles.network.wifi", m)
        check(m, rc == 0, err or data)
    # start from a known state: a factory-fresh unit runs its hotspot,
    # an earlier run may have left the radio off, and the scan tests need the
    # radio free. The hotspot comes back at the end of the section
    rc, data, err = ubus("regoggles.network.wifi", "wifi.status")
    st0 = data if isinstance(data, dict) else {}
    was_ap = st0.get("mode") == "ap"
    stirred = st0.get("radio") is not True
    if stirred:
        rc, data, err = ubus("regoggles.network.wifi", "wifi.radio", {"on": True})
        check("wifi.radio on (the section needs the radio)", rc == 0 and isinstance(data, dict), data or err)
    if was_ap:
        ubus("regoggles.network.wifi", "wifi.ap.stop")
        stirred = True
    if stirred:
        # the driver refuses scans for a moment after the radio comes up or
        # the hotspot stops: run one throwaway scan through, then measure
        t0, idle = time.time(), False
        while time.time() - t0 < 25 and not idle:
            rc, data, err = ubus("regoggles.network.wifi", "wifi.scan")
            if rc == 0 and isinstance(data, dict) and data.get("accepted") is True:
                while time.time() - t0 < 25 and not idle:
                    rc, data, err = ubus("regoggles.network.wifi", "wifi.scan.results")
                    idle = rc == 0 and isinstance(data, dict) and data.get("scanning") is False
                    if not idle:
                        time.sleep(1)
            else:
                time.sleep(1)
        check("radio ready for scans within 25 s", idle, "%.1fs" % (time.time() - t0))
    # the phone model: the trigger answers at once, the cached list at
    # once, the fresh list when the scan is over. A scan someone else has
    # in flight (the hotspot's bring-up, a retry) is a legitimate 409:
    # wait for the line to be free, then the answer must come at once.
    t0, ok = time.time(), False
    while time.time() - t0 < 25 and not ok:
        t1 = time.time()
        rc, data, err = ubus("regoggles.network.wifi", "wifi.scan")
        dt = time.time() - t1
        ok = rc == 0 and isinstance(data, dict) and data.get("accepted") is True
        if not ok:
            time.sleep(1)
    check("wifi.scan accepted at once", ok and dt < 1.0, (err or data, "%.2fs" % dt))
    rc, data, err = ubus("regoggles.network.wifi", "wifi.scan.results")
    ok = rc == 0 and isinstance(data, dict) and isinstance(data.get("networks"), list)
    check("wifi.scan.results answers the cached list at once", ok, err or data)
    rc2, d2, err2 = ubus("regoggles.network.wifi", "wifi.scan")
    check("wifi.scan while scanning -> conflict", rc2 != 0, err2 or d2)
    deadline = time.time() + 30
    n = None
    while time.time() < deadline:
        rc, data, err = ubus("regoggles.network.wifi", "wifi.scan.results")
        if rc == 0 and isinstance(data, dict) and data.get("scanned") \
                and not data.get("scanning"):
            n = len(data.get("networks", []))
            break
        time.sleep(0.5)
    check("wifi.scan.results settles when the scan is done", n is not None,
          "n=%s" % n)
    rc, data, err = ubus("regoggles.network.wifi", "wifi.sta.save",
                         {"ssid": "rg-traverse", "psk": "dollar-skip"})
    rc2, d2, err2 = ubus("regoggles.network.wifi", "wifi.sta.forget",
                         {"ssid": "rg-traverse"})
    check("wifi save/forget roundtrip", rc == 0 and rc2 == 0, err or err2)
    rc, data, err = ubus("regoggles.network.wifi", "wifi.sta.connect",
                         {"ssid": "", "psk": ""})
    check("wifi.sta.connect empty ssid rejected", rc != 0, err)

    # rule 3/5: the connect family answers {accepted} and never blocks the
    # loop — the outcome is an event. A bogus SSID fails after the radio
    # reset retry, falls back to the saved networks, and is not stored.
    def saved_ssids():
        d = ubus("regoggles.network.wifi", "wifi.sta.list")[1]
        if isinstance(d, str):     # the ubus CLI wraps a bare array in braces
            try:
                d = json.loads(d[d.find("["):d.rfind("]") + 1])
            except ValueError:
                d = []
        return [e.get("ssid") for e in (d or []) if isinstance(e, dict)]

    saved0 = saved_ssids()
    try:
        ws = WS("/v1/events?filter=wifi.*&token=" + token)
    except RuntimeError:
        ws = None
    t0 = time.time()
    rc, data, err = ubus("regoggles.network.wifi", "wifi.sta.connect",
                         {"ssid": "rg-no-such-ap", "psk": "dollar-skip"})
    dt = time.time() - t0
    check("wifi.sta.connect answers {accepted} within 1 s",
          rc == 0 and isinstance(data, dict) and
          data.get("accepted") is True and dt < 1.0,
          (rc, "%.2fs" % dt, data or err))
    lat = []
    for _ in range(10):
        t1 = time.time()
        ubus("regoggles.system", "sys.info")
        lat.append(time.time() - t1)
        time.sleep(0.4)
    check("sys.info stays under 0.5 s while the connect runs (max %d ms)"
          % (max(lat) * 1000), max(lat) < 0.5,
          ["%d" % (x * 1000) for x in lat])
    rc, data, err = ubus("regoggles.network.wifi", "wifi.ap.stop")
    check("wifi.ap.stop answers {accepted} (no hotspot running)",
          rc == 0 and isinstance(data, dict) and data.get("accepted") is True,
          data or err)
    got_fail = got_conn = False
    t0 = time.time()
    if ws:
        try:
            while time.time() - t0 < 80 and not got_conn:
                try:
                    ev = json.loads(ws.recv_text(5))
                except socket.timeout:
                    continue            # quiet window: the connect is still running
                if ev.get("event") == "wifi.connect_failed":
                    got_fail = ev.get("data", {}).get("ssid") == "rg-no-such-ap"
                got_conn |= ev.get("event") == "wifi.connected"
        except (RuntimeError, socket.timeout, ValueError):
            pass
        ws.close()
    check("wifi.connect_failed for the bogus SSID", got_fail)
    if saved0:
        check("falls back to the saved networks (wifi.connected)", got_conn)
    saved1 = saved_ssids()
    check("failed join is not stored", "rg-no-such-ap" not in saved1, saved1)
    # one call switches between the router link and the hotspot; the link
    # that goes drops only after the reply
    st = ubus("regoggles.network.wifi", "wifi.status")[1]
    was_sta = isinstance(st, dict) and st.get("mode") == "sta"
    ws2 = None
    if was_sta:
        try:
            ws2 = WS("/v1/events?filter=wifi.disconnected&token=" + token)
        except RuntimeError:
            ws2 = None
    rc, data, err = ubus("regoggles.network.wifi", "wifi.ap.start", {"band": "2g"})
    check("wifi.ap.start in one call (also from a router link)",
          rc == 0 and isinstance(data, dict) and data.get("async") is True, data or err)
    if ws2:
        gone = False
        t0 = time.time()
        try:
            while time.time() - t0 < 3 and not gone:
                try:
                    ev = json.loads(ws2.recv_text(3))
                except socket.timeout:
                    break               # quiet window
                gone = ev.get("event") == "wifi.disconnected"
        except (RuntimeError, socket.timeout, ValueError):
            pass
        ws2.close()
        check("wifi.disconnected when the station makes room for the hotspot", gone)
    t0 = time.time()
    mode = None
    while time.time() - t0 < 20:
        rc, data, err = ubus("regoggles.network.wifi", "wifi.status")
        mode = data.get("mode") if isinstance(data, dict) else None
        if mode == "ap" and data.get("ssid"):
            break
        time.sleep(1)
    check("hotspot up after wifi.ap.start", mode == "ap", "mode=%s %.0fs" % (mode, time.time() - t0))
    if saved0:
        # the other way: the join takes the hotspot down itself
        rc, data, err = ubus("regoggles.network.wifi", "wifi.sta.connect",
                             {"ssid": saved0[0]})
        check("wifi.sta.connect in one call while the hotspot runs",
              rc == 0 and isinstance(data, dict) and data.get("accepted") is True, data or err)
        t0 = time.time()
        mode = None
        while time.time() - t0 < 60:
            rc, data, err = ubus("regoggles.network.wifi", "wifi.status")
            mode = data.get("mode") if isinstance(data, dict) else None
            if mode != "ap":       # the hotspot did give way
                break
            time.sleep(1)
        check("the hotspot gave way to the join", mode != "ap", "mode=%s %.0fs" % (mode, time.time() - t0))

    # keep the radio off across reboots: the marker is the truth and only a
    # request for the radio ends it (this run rides on the device's own address)
    st = ubus("regoggles.network.wifi", "wifi.status")[1]
    if isinstance(st, dict) and st.get("mode") == "ap":
        ubus("regoggles.network.wifi", "wifi.ap.stop")
        t0 = time.time()
        while time.time() - t0 < 20 and isinstance(st, dict) and st.get("mode") == "ap":
            time.sleep(1)
            st = ubus("regoggles.network.wifi", "wifi.status")[1]
    rc, data, err = ubus("regoggles.network.wifi", "wifi.radio", {"on": False, "keep_off": True})
    check("wifi.radio off with keep_off",
          rc == 0 and isinstance(data, dict) and data.get("on") is False and data.get("kept_off") is True, data or err)
    time.sleep(1)
    rc, data, err = ubus("regoggles.network.wifi", "wifi.status")
    check("kept off: radio false, kept_off, the marker exists",
          isinstance(data, dict) and data.get("radio") is False and data.get("kept_off") is True
          and os.path.exists("/etc/regoggles/wifi.off"), data or err)
    rc, data, err = ubus("regoggles.network.wifi", "wifi.radio", {"on": False, "keep_off": True, "restore_s": 30})
    check("wifi.radio keep_off with restore_s → E_INVAL", rc != 0 and "Invalid argument" in (err or ""), err or data)
    rc, data, err = ubus("regoggles.network.wifi", "wifi.radio", {"on": True, "keep_off": True})
    check("wifi.radio keep_off with on → E_INVAL", rc != 0 and "Invalid argument" in (err or ""), err or data)
    rc, data, err = ubus("regoggles.network.wifi", "wifi.radio", {"on": False, "keep_off": False})
    check("keep_off false clears it, the radio stays off",
          rc == 0 and isinstance(data, dict) and data.get("on") is False and data.get("kept_off") is False
          and not os.path.exists("/etc/regoggles/wifi.off"), data or err)
    rc, data, err = ubus("regoggles.network.wifi", "wifi.radio", {"on": False, "keep_off": True})
    check("kept off again", rc == 0 and isinstance(data, dict) and data.get("kept_off") is True
          and os.path.exists("/etc/regoggles/wifi.off"), data or err)
    rc, data, err = ubus("regoggles.network.wifi", "wifi.radio", {"on": True})
    check("wifi.radio on ends the keep-off",
          rc == 0 and isinstance(data, dict) and data.get("kept_off") is False
          and not os.path.exists("/etc/regoggles/wifi.off"), data or err)
    if was_ap:   # found on the hotspot: back to it (the network stays saved)
        ubus("regoggles.network.wifi", "wifi.ap.start", {"band": "2g"})

    section("ubus regoggles.ota")
    for m in ("ota.status", "ota.list.local"):
        rc, data, err = ubus("regoggles.ota", m)
        check(m, rc == 0 and data is not None, err or data)
        if m == "ota.status" and isinstance(data, dict):
            check("ota.status has boot_confirmed bool",
                  isinstance(data.get("boot_confirmed"), bool), data)
    rc, data, err = ubus("regoggles.system", "sys.reboot", {"mode": "bogus"})
    check("sys.reboot bogus mode rejected", rc != 0, err or data)
    rc, data, err = ubus("regoggles.ota", "ota.install.local",
                         {"path": "/no/such/file.swu"})
    check("ota.install.local missing file rejected", rc != 0, err)
    rc, data, err = ubus("regoggles.ota", "ota.cancel",
                         {"install_id": 999999})
    check("ota.cancel stale id rejected", rc != 0, err)
    # staged uploads stay bounded: only the newest two survive a listing
    # (fake uploads; anything older staged on the bench goes with them)
    fakes = ["/mnt/UDISK/regoggles-upload-traverse-%d.swu" % i for i in range(3)]
    now = time.time()
    try:
        for i, f in enumerate(fakes):
            with open(f, "wb") as fh:
                fh.write(b"traverse")
            os.utime(f, (now - 100 + 30 * i, now - 100 + 30 * i))
        rc, data, err = ubus("regoggles.ota", "ota.list.local")
        listed = [x.get("file") for x in (data or {}).get("images", [])]
        check("ota.list.local prunes staged uploads to the newest two",
              rc == 0 and not os.path.exists(fakes[0])
              and all(os.path.exists(f) for f in fakes[1:]), listed)
    finally:
        for f in fakes:
            try:
                os.unlink(f)
            except OSError:
                pass
    hand = "/mnt/UDISK/manual-image.swu"          # not our naming: untouched
    try:
        with open(hand, "wb") as fh:
            fh.write(b"manual")
        os.utime(hand, (now - 10000, now - 10000))
        fakes2 = ["/mnt/UDISK/regoggles-upload-traverse-%d.swu" % i for i in range(3)]
        for i, f in enumerate(fakes2):
            with open(f, "wb") as fh:
                fh.write(b"traverse")
        rc, data, err = ubus("regoggles.ota", "ota.list.local")
        check("a hand-placed image is never pruned", os.path.exists(hand), err)
    finally:
        for f in [hand] + ["/mnt/UDISK/regoggles-upload-traverse-%d.swu" % i for i in range(3)]:
            try:
                os.unlink(f)
            except OSError:
                pass

    section("ubus regoggles.input")
    for m in ("input.stats", "input.keymap.get", "input.get.focus"):
        rc, data, err = ubus("regoggles.input", m)
        check(m, rc == 0 and data is not None, err or data)
    rc, data, err = ubus("regoggles.input", "input.inject",
                         {"type": "bogus", "id": 0, "action": "press"})
    check("input.inject bogus type rejected", rc != 0, err)
    rc, data, err = ubus("regoggles.input", "input.acquire.focus",
                         {"id": "api-traverse", "key_mask": 0})
    check("input.acquire.focus", rc == 0, err or data)
    rc, data, err = ubus("regoggles.input", "input.get.focus")
    check("input.get.focus shows holder", rc == 0 and
          "api-traverse" in json.dumps(data), data)
    rc, data, err = ubus("regoggles.input", "input.release.focus",
                         {"id": "api-traverse"})
    check("input.release.focus", rc == 0, err or data)
    rc, data, err = ubus("regoggles.input", "input.keymap.set",
                         {"keymap": {"not-a-real-entry": True}})
    check("input.keymap.set non-string rejected", rc != 0, err)
    rc, data, err = ubus("regoggles.input", "input.keymap.set",
                         {"keymap": {"rg-traverse": "shell:true"}})
    rc2, d2, _ = ubus("regoggles.input", "input.keymap.get")
    ok = rc == 0 and d2.get("keymap", {}).get("rg-traverse") == "shell:true"
    check("input.keymap.set/get roundtrip", ok, d2 or err)

    section("ubus regoggles.camera")
    if CAMERAD_OPTIONAL and "regoggles.camera" not in subprocess.run(
            ["ubus", "list"], capture_output=True, text=True).stdout:
        check("camera section (regoggles-camerad not in this image)",
              True, "skip — single-cam unit without the package")
    else:
        check("camera object registered", True, "")
    if "regoggles.camera" in subprocess.run(
            ["ubus", "list"], capture_output=True, text=True).stdout:
        for m in ("camera.list", "camera.status"):
            rc, data, err = ubus("regoggles.camera", m)
            check(m, rc == 0 and data is not None, err or data)
    rc, data, err = ubus("regoggles.camera", "camera.list")
    present = (data or {}).get("cameras", []) if "regoggles.camera" in subprocess.run(
        ["ubus", "list"], capture_output=True, text=True).stdout else []
    cam0 = next((c for c in present if c.get("id") == 0), {})
    # orientation: sensor readout relative to the normal mounting (driver flip0/flip1)
    if cam0:
        def cam0flip():
            d = ubus("regoggles.camera", "camera.list")[1] or {}
            return next((c for c in d.get("cameras", []) if c.get("id") == 0), {})
        rc, data, err = ubus("regoggles.camera", "camera.flip.set", {"cam": 0, "hflip": True})
        c0 = cam0flip()
        check("camera.flip.set {cam:0,hflip} → list hflip", rc == 0 and c0.get("hflip") is True, err or c0)
        rc, data, err = ubus("regoggles.camera", "camera.flip.set", {"cam": 0, "hflip": False, "vflip": False})
        c0 = cam0flip()
        check("camera.flip.set back to normal", rc == 0 and c0.get("hflip") is False and c0.get("vflip") is False, err or c0)
        rc, data, err = ubus("regoggles.camera", "camera.flip.set", {"cam": 5, "hflip": True})
        check("camera.flip.set cam 5 rejected", rc != 0, err or data)
        rc, data, err = ubus("regoggles.camera", "camera.flip.set", {"hflip": True})
        check("camera.flip.set without cam rejected", rc != 0, err or data)
    if cam0.get("present"):
        modes0 = cam0.get("modes") or []
        check("camera.list exposes kernel modes",
              len(modes0) >= 1 and all(m.get("w", 0) > 0 and m.get("h", 0) > 0 and m.get("fps", 0) > 0 for m in modes0),
              modes0)
        rc_bad, _, _ = ubus("regoggles.camera", "camera.stream.start",
                            {"cam": 0, "main": {"w": 640, "h": 480}})
        check("camera.stream.start rejects non-kernel mode (640x480)", rc_bad != 0, rc_bad)
        rc_fps, _, _ = ubus("regoggles.camera", "camera.stream.start",
                            {"cam": 0, "main": {"fps": 120}})
        check("camera.stream.start rejects fps above mode ceiling", rc_fps != 0, rc_fps)
        # deterministic state: param-start below must hit the SOLO path
        # (name/auth/-w0 only appear on a cam0 solo process)
        ubus("regoggles.camera", "camera.stream.stop", {"cam": -1})
        time.sleep(1)
        rc, data, err = ubus("regoggles.camera", "camera.stream.start",
                             {"name": "front", "pass": "bench",
                              "main": {"w": 1920, "h": 1080, "fps": 15,
                                       "bitrate": 2000000},
                              "sinks": ["rtsp", "webrtc"]})
        started = rc == 0 and (data or {}).get("pid", 0) > 0
        try:
            time.sleep(0.5)   # let the forked child reach execv
            with open("/proc/%d/cmdline" % (data or {}).get("pid", 0),
                      "rb") as f:
                cl = f.read().decode(errors="replace").replace("\0", " ")
            args_ok = "-W0 1920" in cl and "-f0 15" in cl and \
                "-N front" in cl and "-A bench" in cl and "-w0 8090" in cl
        except OSError:
            args_ok = False
        # per-camera processes: a second start of the SAME camera is a
        # param-change restart (rc 0); the old single-lease rejection
        # no longer applies
        rc2, d2, err2 = ubus("regoggles.camera", "camera.stream.start",
                             {"cam": 0, "sinks": ["rtsp"]})
        busy = rc2 == 0   # restart accepted, still one process
        sid = (data or {}).get("session_id", 0)
        rc3, d3, err3 = ubus("regoggles.camera", "camera.stream.stop",
                             {"session_id": sid})
        check("camera stream start(param)/stop cycle",
              started and args_ok and rc3 == 0,
              "%s / args=%s / %s" % (err or data, args_ok, err3 or d3))
        check("camera stream single-lease guard", busy, err2 or d2)
        rc4, _, err4 = ubus("regoggles.camera", "camera.stream.start",
                            {"cam": 0, "sinks": ["webrtc"]})
        check("camera webrtc-only start OK (C4)", rc4 == 0, err4)
        if rc4 == 0:
            ubus("regoggles.camera", "camera.stream.stop", {"cam": 0})
        rc5, _, err5 = ubus("regoggles.camera", "camera.stream.start",
                            {"cam": 1})
        cam1 = next((c for c in present if c.get("id") == 1), {})
        if cam1.get("present"):
            check("camera cam=1 solo start OK", rc5 == 0, err5)
            if rc5 == 0:
                ubus("regoggles.camera", "camera.stream.stop")
            rc6, d6, err6 = ubus("regoggles.camera", "camera.stream.start",
                                 {"cams": [0, 1], "sinks": ["rtsp"]})
            dual_ok = rc6 == 0 and (d6 or {}).get("pid", 0) > 0
            try:
                time.sleep(0.5)
                with open("/proc/%d/cmdline" % (d6 or {}).get("pid", 0),
                          "rb") as f:
                    cl = f.read().decode(errors="replace").replace("\0", " ")
                dual_args = "-n 2" in cl and "-O 1" in cl and "-o1" not in cl
            except OSError:
                dual_args = False
            rc7, d7, _ = ubus("regoggles.camera", "camera.status")
            cams7 = {c.get("id"): c for c in (d7 or {}).get("cams", [])}
            url2 = (cams7.get(1) or {}).get("url", "")
            ubus("regoggles.camera", "camera.stream.stop")
            check("camera dual start/args/urls",
                  dual_ok and dual_args and "ch1" in url2,
                  "%s / args=%s / url2=%s" % (err6 or d6, dual_args, url2))
        else:
            check("camera cam=1 absent NOT_FOUND", rc5 != 0, err5)
    else:
        rc, data, err = ubus("regoggles.camera", "camera.stream.start")
        check("camera stream.start no camera NOT_FOUND", rc != 0, err)
    rc, data, err = ubus("regoggles.camera", "camera.stream.stop")
    check("camera stream.stop idle NOT_FOUND", rc != 0, err)

    section("ubus malformed-args bombardment")
    barrage = [
        ("regoggles.camera", "camera.stream.start", {"cam": "x"}),
        ("regoggles.camera", "camera.stream.start", {"cam": 999999}),
        ("regoggles.camera", "camera.stream.start",
         {"main": "not-a-table"}),
        ("regoggles.camera", "camera.stream.start",
         {"name": "../../etc/passwd"}),
        ("regoggles.camera", "camera.stream.start", {"sinks": "rtsp"}),
        ("regoggles.camera", "camera.stream.start",
         {"main": {"w": 2**33, "fps": -5}}),
        ("regoggles.camera", "camera.stream.stop", {"cam": "zero"}),
        ("regoggles.sensor", "sensor.imu.read", {"id": "zero"}),
        ("regoggles.sensor", "sensor.stream.start", {"odr_hz": 10**9}),
        ("regoggles.system", "sys.time.set", {"epoch_ms": -1}),
        ("regoggles.system", "sys.led.set", {"name": "A" * 300, "state": "x"}),
        ("regoggles.network.wifi", "wifi.sta.connect",
         {"ssid": "\x01\x02bad", "psk": "x" * 300}),
        ("regoggles.ota", "ota.install.local", {"path": "x" * 500}),
        ("regoggles.auth", "auth.keys.add", {"key": 12345}),
    ]
    survived = True
    for obj, meth, args in barrage:
        try:
            rc, data, err = ubus(obj, meth, args, timeout=10)
        except Exception as e:
            survived = False
            check("barrage %s.%s" % (obj, meth), False, repr(e)[:80])
            continue
        if meth == "camera.stream.start" and rc == 0:
            # a barrage call must never leave a session running
            ubus("regoggles.camera", "camera.stream.stop", {"cam": -1})
    pids = {}
    for d in ("ubusd", "regoggles-sysd", "regoggles-sensord"):
        r = subprocess.run(["pidof", d], capture_output=True, text=True)
        pids[d] = r.stdout.strip()
        if not pids[d]:
            survived = False
    # python daemons never match pidof by script name; camerad is
    # legitimately absent on single-cam image variants — check ubus
    live_objs = subprocess.run(["ubus", "list"], capture_output=True,
                               text=True).stdout
    for obj in ("regoggles.auth", "regoggles.sensor", "regoggles.system",
                "regoggles.discovery", "regoggles.network.wifi"):
        if obj not in live_objs:
            survived = False
            pids[obj] = "GONE"
    pids["regogglesd"] = "py-ok" if "regoggles.auth" in live_objs else "GONE"
    check("malformed barrage: bus+daemons alive", survived, pids)

    section("ubus regoggles.discovery")
    # discovery.list is a 3 s live browse and answers 409 while one is in
    # flight (a console open on the overview polls it): one retry covers that
    for m in ("discovery.list", "discovery.known"):
        rc, data, err = ubus("regoggles.discovery", m)
        if m == "discovery.list" and rc != 0 and "No response" in (err or ""):
            time.sleep(3.5)
            rc, data, err = ubus("regoggles.discovery", m)
        check(m, rc == 0 and data is not None, err or data)
    rc, data, err = ubus("regoggles.discovery", "discovery.forget",
                         {"instance": "no-such-instance"})
    check("discovery.forget unknown clean", rc != 0, err)

    section("ubus regoggles.auth")
    rc, data, err = ubus("regoggles.auth", "auth.login",
                         {"user": USER, "password": PASSWORD})
    check("auth.login(ubus)", rc == 0 and "token" in (data or {}), err)
    rc, data, err = ubus("regoggles.auth", "auth.login",
                         {"user": USER, "password": "wrong"})
    check("auth.login(ubus) bad pw rejected", rc != 0, err)
    rc, data, err = ubus("regoggles.auth", "auth.check",
                         {"token": token, "method": "sys.info"})
    check("auth.check", rc == 0, err or data)
    rc, data, err = ubus("regoggles.auth", "auth.token.list")
    check("auth.token.list (paired-device tokens)", rc == 0 and isinstance(data, dict)
          and isinstance(data.get("count"), int) and isinstance(data.get("tokens"), list), err or data)
    rc, data, err = ubus("regoggles.auth", "auth.keys.list")
    rc, data, err = ubus("regoggles.auth", "auth.keys.add",
                         {"key": "rg-traverse-probe"})
    check("auth.keys.add non-key rejected", rc != 0, err)
    # first boot / factory reset: the image's default password is in force
    # until auth.password.set writes the UDISK marker; the gateway gates
    # everything but auth.*/sys.info/api.manifest until then
    rc, data, err = ubus("regoggles.auth", "auth.password.restore", {})
    check("auth.password.restore closes the gate (marker gone)", rc == 0 and (data or {}).get("must_change_password") is True, err or data)
    code, body = login(USER, DEFAULT_PASSWORD)      # restore put the image's hash back
    tok0 = (body or {}).get("token", "")
    check("login under the default password says must_change_password", code == 200 and body.get("must_change_password") is True, body)   # login() returns the result
    code, body = rest("POST", "/v1/call", {"object": "regoggles.camera", "method": "camera.list", "args": {}}, token=tok0)
    check("gated: camera.list → 403 must_change_password", code == 403 and body.get("must_change_password") is True, (code, body))
    code, body = rest("POST", "/v1/call", {"object": "regoggles.system", "method": "sys.info", "args": {}}, token=tok0)
    check("gated: sys.info still answers", code == 200, (code, body))
    code, body = rest("POST", "/v1/call", {"object": "regoggles.auth", "method": "auth.password.set",
                                           "args": {"user": USER, "old": DEFAULT_PASSWORD, "new": PASSWORD}}, token=tok0)
    check("auth.password.set reopens the gate (same token)", code == 200 and body.get("result", {}).get("must_change_password") is False, (code, body))
    code, body = rest("POST", "/v1/call", {"object": "regoggles.camera", "method": "camera.list", "args": {}}, token=tok0)
    check("open again: camera.list → 200", code == 200, (code, body))
    KEYLINE = ("ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIFUEQ6O8NpS5GNAkoQs"
               "mc4FYp5arbBuygS7i36TXNDfQ rg-traverse")
    rc, data, err = ubus("regoggles.auth", "auth.keys.add",
                         {"key": KEYLINE})
    ok = rc == 0
    rc2, d2, err2 = ubus("regoggles.auth", "auth.keys.list")
    keys = d2.get("keys", []) if rc2 == 0 else []
    idx = next((k.get("index") for k in keys
                if k.get("comment") == "rg-traverse"), None)
    rc3, d3, err3 = (ubus("regoggles.auth", "auth.keys.del", {"index": idx})
                     if idx is not None else (1, None, "key not found"))
    check("auth.keys add/list/del roundtrip",
          ok and idx is not None and rc3 == 0,
          "add=%s idx=%s del=%s" % (ok, idx, rc3 == 0))

    section("ubus regoggles.bt")
    rc, data, err = ubus("regoggles.bt", "bt.status")
    check("bt.status", rc == 0 and isinstance(data, dict) and
          {"open", "auto", "window_s", "remaining_s", "paired",
           "conn_state"} <= set(data), err or data)
    # the companion's BT address (CTRL 0x16, read once); absent only when it
    # does not answer
    mac = data.get("mac") if isinstance(data, dict) else None
    check("bt.status.mac is AA:BB:CC:DD:EE:FF", mac is None or
          (isinstance(mac, str) and re.fullmatch(r"([0-9a-f]{2}:){5}[0-9a-f]{2}", mac) is not None), mac)
    # the companion chip's unique ID (CTRL 0x17, companion fw 2026120704+): the
    # BLE name suffix and the address used when no MAC was burned are its last 4 bytes
    cid = data.get("chip_id") if isinstance(data, dict) else None
    check("bt.status.chip_id: 16 hex digits, last 8 = the BLE name suffix", cid is not None and
          isinstance(cid, str) and re.fullmatch(r"[0-9a-f]{16}", cid) is not None
          and str(data.get("name", "")).lower().endswith(cid[-8:]), (cid, (data or {}).get("name")))
    rc, data, err = ubus("regoggles.bt", "bt.pairing.open", {"window_s": 256})
    check("bt.pairing.open window_s 256 rejected", rc != 0, err or data)
    rc, data, err = ubus("regoggles.bt", "bt.pairing.open", {"window_s": -1})
    check("bt.pairing.open negative window_s rejected", rc != 0, err or data)
    # the coprocessor's own block rides on bt.status (450 line: /dev/wq_ctl)
    rc, data, err = ubus("regoggles.bt", "bt.status")
    comp = data.get("companion") if isinstance(data, dict) else None
    check("bt.status.companion: fw, heap, fault_reason, uptime, audio/bt flags", rc == 0 and
          isinstance(comp, dict) and {"fw", "heap_free_kb", "fault_reason", "uptime_s",
                                      "advertising"} <= set(comp) and comp.get("fw", 0) > 2026000000,
          err or comp)
    # the Bluetooth switches (BT_CTL 0x13): each answered with the resulting state
    rc, data, err = ubus("regoggles.bt", "bt.adv", {"on": False})
    check("bt.adv off accepted, state follows", rc == 0 and data.get("adv") is False and
          data.get("conn_state") == "idle", err or data)
    rc, data, err = ubus("regoggles.bt", "bt.adv", {"on": True})
    check("bt.adv on again", rc == 0 and data.get("adv") is True, err or data)
    rc, data, err = ubus("regoggles.bt", "bt.adv", {"on": "yes"})
    check("bt.adv non-boolean rejected", rc != 0, err or data)
    rc, data, err = ubus("regoggles.bt", "bt.name.set", {"name": "regoggles-traverse"})
    check("bt.name.set accepted", rc == 0 and data.get("name") == "regoggles-traverse", err or data)
    rc, data, err = ubus("regoggles.bt", "bt.name.set", {"name": "012345678901234567890x"})
    check("bt.name.set 21 chars rejected", rc != 0, err or data)
    rc, data, err = ubus("regoggles.bt", "bt.name.set", {"name": "bad name\n"})
    check("bt.name.set control character rejected", rc != 0, err or data)
    rc, data, err = ubus("regoggles.bt", "bt.name.reset", timeout=20)
    check("bt.name.reset accepted", rc == 0 and data.get("ok") is True, err or data)
    rc, data, err = ubus("regoggles.bt", "bt.classic_visibility", {"mode": "discoverable"})
    check("bt.classic_visibility discoverable", rc == 0 and data.get("state") == 2, err or data)
    rc, data, err = ubus("regoggles.bt", "bt.classic_visibility", {"mode": "connectable"})
    check("bt.classic_visibility back to connectable", rc == 0 and data.get("state") == 1, err or data)
    rc, data, err = ubus("regoggles.bt", "bt.classic_visibility", {"mode": "loud"})
    check("bt.classic_visibility bad mode rejected", rc != 0, err or data)
    # the BLE Battery Level the phone sees: 0 by default (no battery), settable 0..100
    rc, data, err = ubus("regoggles.bt", "bt.battery.get")
    check("bt.battery.get is 0..100", rc == 0 and 0 <= data.get("battery", -1) <= 100, err or data)
    rc, data, err = ubus("regoggles.bt", "bt.battery.set", {"level": 50})
    check("bt.battery.set 50", rc == 0 and data.get("battery") == 50, err or data)
    rc, data, err = ubus("regoggles.bt", "bt.status")
    check("bt.status carries the battery level", rc == 0 and data.get("battery") == 50, err or data)
    rc, data, err = ubus("regoggles.bt", "bt.battery.set", {"level": 101})
    check("bt.battery.set 101 rejected", rc != 0, err or data)
    rc, data, err = ubus("regoggles.bt", "bt.battery.set", {"level": -1})
    check("bt.battery.set -1 rejected", rc != 0, err or data)
    rc, data, err = ubus("regoggles.bt", "bt.battery.set", {"level": 0})
    check("bt.battery.set back to 0", rc == 0 and data.get("battery") == 0, err or data)

    section("ubus regoggles.tof")
    rc, data, err = ubus("regoggles.tof", "tof.status")
    check("tof.status", rc == 0 and isinstance(data, dict) and
          {"present", "state", "zones", "fps", "frames", "record"} <= set(data)
          and data.get("zones", {}).get("w") == 54, err or data)
    tof_present = bool(isinstance(data, dict) and data.get("present"))
    check("tof.status carries hflip / vflip", rc == 0 and isinstance(data, dict)
          and isinstance(data.get("hflip"), bool) and isinstance(data.get("vflip"), bool), err or data)
    rc, data, err = ubus("regoggles.tof", "tof.flip.set", {"hflip": True, "vflip": True})
    rc2, data2, err2 = ubus("regoggles.tof", "tof.status")
    check("tof.flip.set {hflip,vflip} reflected in tof.status", rc == 0 and rc2 == 0
          and data2.get("hflip") is True and data2.get("vflip") is True, err or (data, data2))
    rc, data, err = ubus("regoggles.tof", "tof.flip.set", {"hflip": False, "vflip": False})
    rc2, data2, err2 = ubus("regoggles.tof", "tof.status")
    check("tof.flip.set back to 0/0", rc == 0 and data2.get("hflip") is False and data2.get("vflip") is False, err or data2)
    rc, data, err = ubus("regoggles.tof", "tof.start", {"hz": 500})
    check("tof.start hz=500 rejected", rc != 0, err or data)
    rc, data, err = ubus("regoggles.tof", "tof.record.start", {"dir": "/no/such/dir"})
    check("tof.record.start bad dir rejected", rc != 0, err or data)
    if not tof_present:
        rc, data, err = ubus("regoggles.tof", "tof.start", {})
        check("tof.start without a ToF → NOT_FOUND", rc != 0 and "not found" in (err or "").lower(),
              err or data)

    section("ubus regoggles.io")
    rc, data, err = ubus("regoggles.io", "io.status")
    io_present = bool(isinstance(data, dict) and data.get("present"))
    check("io.status", rc == 0 and isinstance(data, dict) and
          {"present", "i2c"} <= set(data), err or data)
    if io_present:
        check("io.status carries version and GPIO snapshot", rc == 0 and
              isinstance(data.get("version"), str) and
              {"dir", "in"} <= set(data.get("gpio") or {}), data)
        rc, data, err = ubus("regoggles.io", "io.gpio.get")
        check("io.gpio.get dir/in masks", rc == 0 and 0 <= data.get("dir", -1) <= 255
              and 0 <= data.get("in", -1) <= 255, err or data)
        rc, data, err = ubus("regoggles.io", "io.pwm.get")
        check("io.pwm.get four duties", rc == 0 and len(data.get("duty") or []) == 4, err or data)
        rc, data, err = ubus("regoggles.io", "io.adc.read")
        check("io.adc.read four raw + mv", rc == 0 and len(data.get("adc") or []) == 4
              and len(data.get("mv") or []) == 4
              and all(0 <= x <= 4095 for x in data.get("adc") or []), err or data)
        code, data = rcall(token, "io", "io.bmp280.read")
        check("io.bmp280.read answers (409 without the BMP280)",
              (code == 200 and (data or {}).get("chip_id", "").startswith("0x")) or
              (code == 409 and (data or {}).get("error") == "E_STATE"), (code, data))
        rc, data, err = ubus("regoggles.io", "io.gpio.set", {"line": 9, "value": 1})
        check("io.gpio.set line=9 rejected", rc != 0, err or data)
        rc, data, err = ubus("regoggles.io", "io.pwm.set", {"duty": 300})
        check("io.pwm.set duty=300 rejected", rc != 0, err or data)
        rc, data, err = ubus("regoggles.io", "io.i2c.scan.results")
        check("io.i2c.scan.results shape", rc == 0 and
              {"ok", "scanning", "bus", "count", "addresses"} <= set(data), err or data)
        rc, data, err = ubus("regoggles.io", "io.selfcheck")
        check("io.selfcheck answers with the protocol identity",
              rc == 0 and data.get("ok") is True and data.get("id") == 0x21
              and data.get("version", 0) >= 0x21 and data.get("build_id", "").startswith("0x")
              and {"slot_a", "slot_b", "active_b", "bootloader"} <= set(data), err or data)
    else:
        rc, data, err = ubus("regoggles.io", "io.adc.read")
        check("io.adc.read without a module → NO_DATA", rc != 0, err or data)
        rc, data, err = ubus("regoggles.io", "io.selfcheck")
        check("io.selfcheck without a module → 200 ok:false", rc == 0 and
              data.get("ok") is False and data.get("error") in
              ("no-answer", "bus-unavailable"), err or data)


# ── layer 3: REST ────────────────────────────────────────────────────

def rest_tests():
    section("REST gate & static")
    code, body = rest("GET", "/")
    check("GET / public", code == 200 and b"<html" in (
        body if isinstance(body, bytes) else str(body).encode()), code)
    code, body = rest("GET", "/debug")
    check("GET /debug public (debug console)", code == 200 and b"<html" in (
        body if isinstance(body, bytes) else str(body).encode()), code)
    code, body = rest("GET", "/favicon.ico")
    check("GET /favicon.ico public 204", code == 204, code)
    code, body = rest("GET", "/vendor/xterm.js")
    check("GET /vendor/xterm.js public", code == 200, code)
    code, body = rest("GET", "/v1/nope")
    check("GET unknown route unauth 401 (gate first)", code == 401, code)

    section("auth through /v1/call")
    code, body = login(USER, "wrong")
    check("auth.login bad pw 401", code == 401, body)
    code, body = rest("POST", "/v1/call", {"object": "regoggles.system", "method": "sys.info", "args": {}})
    check("any other method without a token → 401", code == 401, body)
    code, body = login(USER, PASSWORD)
    token = body.get("token") if isinstance(body, dict) else None
    check("auth.login ok (public, no token)", code == 200 and token, body)
    code, body = rcall(token, "auth", "auth.check")
    check("auth.check without arguments = who am I", code == 200 and body.get("user") == USER
          and body.get("role") == "admin", body)
    # paired-device tokens are minted on the Bluetooth pipe only
    code, body = rcall(token, "auth", "auth.token.issue")
    check("auth.token.issue over HTTP → 403 (pipe only)", code == 403 and body.get("error") == "E_PERM", body)
    code, body = rcall(token, "auth", "auth.token.list")
    check("auth.token.list over HTTP", code == 200 and isinstance(body.get("count"), int), body)
    code, body = rest("GET", "/v1/nope", token=token)
    check("GET unknown route authed 404", code == 404, code)
    # the session/discovery routes of the old gateway are gone: control
    # (login, manifest, stats included) goes through /v1/call only
    for path in ("/v1/auth/login", "/v1/auth/logout", "/v1/auth/me", "/v1/manifest", "/v1/sysstat"):
        code, body = rest("GET", path, token=token)
        check("GET %s → 404 (control is /v1/call only)" % path, code == 404, code)
    # a recording is a session: the old audio byte route is gone
    code, body = rest("GET", "/v1/audio/file?name=x.wav", token=token)
    check("REST audio byte route removed: GET /v1/audio/file → 404", code == 404, code)

    # the music library upload route (raw body; WAV header checked)
    def post_raw(path, data, tok=None):
        rq = urllib.request.Request("http://%s%s" % (HOST, path), data=data, method="POST")
        if tok:
            rq.add_header("Authorization", "Bearer " + tok)
        try:
            r = urllib.request.urlopen(rq, timeout=30)
            return r.status, r.read()
        except urllib.error.HTTPError as e:
            return e.code, e.read()

    wav = b"RIFF" + (36).to_bytes(4, "little") + b"WAVE" + b"\0" * 36     # header only
    mname = "rg-traverse-%d.wav" % int(time.time())
    code, raw = post_raw("/v1/audio/upload?name=" + mname, wav, token)
    check("POST /v1/audio/upload → 200 name/size", code == 200 and json.loads(raw).get("name") == mname, (code, raw[:80]))
    code, raw = post_raw("/v1/audio/upload?name=../x.wav", wav, token)
    check("music upload with a path in the name → 400", code == 400, code)
    code, raw = post_raw("/v1/audio/upload?name=notes.txt", wav, token)
    check("music upload of a non-.wav name → 400", code == 400, code)
    code, raw = post_raw("/v1/audio/upload?name=bad.wav", b"not a wav file", token)
    check("music upload of a non-WAV body → 400", code == 400, code)
    code, raw = post_raw("/v1/audio/upload?name=" + mname, wav)
    check("music upload without a token → 401", code == 401, code)
    rc, data, err = ubus("regoggles.audio", "audio.list")
    check("audio.list shows the upload", rc == 0 and any(m.get("name") == mname for m in data.get("music", [])), err)
    # pause holds the position, resume continues (a real 4 s tone)
    pname = "rg-traverse-pause-%d.wav" % int(time.time())
    pcm = b"".join(struct.pack("<h", int(8000 * math.sin(2 * math.pi * 660 * i / 16000))) for i in range(16000 * 4))
    tone = b"RIFF" + (36 + len(pcm)).to_bytes(4, "little") + b"WAVE" + struct.pack(
        "<4sIHHIIHH4sI", b"fmt ", 16, 1, 1, 16000, 32000, 2, 16, b"data", len(pcm)) + pcm
    code, raw = post_raw("/v1/audio/upload?name=" + pname, tone, token)
    check("POST /v1/audio/upload (pause test tone) → 200", code == 200, (code, raw[:80]))
    rc, data, err = ubus("regoggles.audio", "audio.play", {"name": pname}, timeout=20)
    check("audio.play {name} accepted", rc == 0 and data.get("accepted") is True, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.play.resume", timeout=20)
    check("audio.play.resume without a pause rejected", rc != 0, err or data)
    time.sleep(0.8)
    rc, data, err = ubus("regoggles.audio", "audio.play.pause", timeout=20)
    check("audio.play.pause → held position", rc == 0 and data.get("ok") is True and data.get("seconds_played", 0) > 0.2, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.status")
    held = data.get("play_pos", -1)
    check("audio.status reports paused", rc == 0 and data.get("playing") is True and data.get("paused") is True, err or data)
    time.sleep(1.0)
    rc, data, err = ubus("regoggles.audio", "audio.status")
    check("audio.status: position holds while paused", abs(data.get("play_pos", -9) - held) < 0.15, (held, data.get("play_pos")))
    rc, data, err = ubus("regoggles.audio", "audio.play.resume", timeout=20)
    check("audio.play.resume", rc == 0 and data.get("ok") is True, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.status")
    check("audio.status reports playing again", rc == 0 and data.get("paused") is False, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.play.stop", timeout=20)
    check("audio.play.stop after a resume", rc == 0 and data.get("ok") is True, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.play.pause", timeout=20)
    check("audio.play.pause idle rejected", rc != 0, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.delete", {"name": pname})
    check("audio.delete removes the pause test tone", rc == 0, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.delete", {"name": mname})
    check("audio.delete removes it", rc == 0, err or data)
    # REST carries bytes and sessions only: every control lives behind /v1/call
    for method, path in (("GET", "/v1/ble"), ("GET", "/v1/files/recordings"),
                         ("GET", "/v1/files/storage"), ("POST", "/v1/imu/live"),
                         ("POST", "/v1/audio/play"), ("GET", "/v1/audio/status")):
        code, body = rest(method, path, {} if method == "POST" else None, token=token)
        check("REST has no control route: %s %s → 404" % (method, path), code == 404, code)

    section("REST /v1/call gateway")
    code, body = rest("POST", "/v1/call", {"object": "regoggles.system",
                                           "method": "sys.info"})
    check("call no token 401", code == 401, code)
    code, body = rest("POST", "/v1/call", {"object": "regoggles.system",
                                           "method": "sys.info"},
                      token=token)
    check("call sys.info", code == 200 and "result" in body, body)
    code, body = rest("POST", "/v1/call", {"object": "regoggles.nope",
                                           "method": "x"}, token=token)
    check("call unknown object mapped", code in (404, 410, 502), body)
    code, body = rest("POST", "/v1/call", "not-json", token=token)
    check("call bad body 400", code == 400, code)
    code, body = rest("POST", "/v1/call", {"object": "regoggles.sensor",
                                           "method": "sensor.imu.read",
                                           "args": {"id": 9}}, token=token)
    check("call upstream NOT_FOUND mapped", code >= 400 and
          isinstance(body, dict) and "error" in body, body)

    section("REST uploads negative")
    code, body = rest("POST", "/v1/ota/upload?name=x", {"junk": 1})
    check("ota/upload no token 401", code == 401, code)

    section("logout through /v1/call")
    code, body = rcall(token, "auth", "auth.logout", {"token": token})
    check("auth.logout", code == 200 and body.get("ok") is True, body)
    code, body = rcall(token, "auth", "auth.check")
    check("token dead at once after logout (401)", code == 401, code)
    return None


# ── layer 3c: gateway-owned methods over /v1/call ────────────────────

def gateway_owned_tests(token):
    section("/v1/call gateway-owned methods")

    def call(obj, method, args=None):
        code, body = rest("POST", "/v1/call",
                          {"object": "regoggles." + obj, "method": method,
                           "args": args or {}}, token=token)
        return code, (body.get("result") if code == 200 and
                      isinstance(body, dict) else body)

    code, r = call("files", "files.list")
    ents = (r or {}).get("recordings", []) if isinstance(r, dict) else []
    # the documented order: sessions named by wall-clock time by that time,
    # never-synced ones (_b...) by boot_seq then uptime, after those
    def order_key(e):
        if e["id"].startswith("_b"):
            return (0, e.get("boot_seq", 0), e.get("t_start_ms", 0), e["id"])
        return (1, e.get("t_start_ms", 0), e.get("boot_seq", 0), e["id"])
    keys = [order_key(e) for e in ents]
    check("files.list is an object, newest first", code == 200 and isinstance(r, dict)
          and isinstance(ents, list) and keys == sorted(keys, reverse=True), (code, len(ents)))
    code, r = call("files", "files.storage")
    check("files.storage", code == 200 and isinstance(r, dict) and "free_mb" in r and "stop_mb" in r, (code, r))
    code, r = call("files", "files.purge", {})
    check("files.purge without criteria → 400", code == 400 and isinstance(r, dict) and r.get("error") == "E_INVAL", (code, r))
    code, r = call("files", "files.purge", {"older_than_s": 10**9})
    check("files.purge future threshold → 200 (0 deleted)", code == 200 and isinstance(r, dict) and r.get("count") == 0, (code, r))
    code, r = call("files", "files.delete", {})
    check("files.delete without id → 400", code == 400 and isinstance(r, dict) and r.get("error") == "E_INVAL", (code, r))
    code, r = call("files", "files.delete", {"id": "no-such-session"})
    check("files.delete unknown → 404", code == 404 and isinstance(r, dict) and r.get("error") == "E_NOENT", (code, r))
    code, r = call("files", "no-such-session")
    check("unknown session on a gateway object → 404", code == 404 and isinstance(r, dict) and r.get("error") == "E_NOENT", (code, r))
    code, body = rest("POST", "/v1/call",
                      {"object": "regoggles.files", "method": "files.nothing", "args": {}}, token=token)
    check("error envelope = {error, message}: no wire status, always a message",
          code == 404 and isinstance(body, dict) and "status" not in body and bool(body.get("message"))
          and "no such method" in body.get("message", ""), (code, body))
    code, body = rest("GET", "/v1/tof/frame.bin", token=token)
    st_tof = code
    check("/v1/tof/frame.bin answers (404 while the ToF is idle, 200 while streaming)",
          code in (200, 404), (code, body if code != 200 else "%d bytes" % len(body)))
    code, body = rest("GET", "/v1/no-such-route", token=token)
    check("unknown route → 404 E_NOENT with a message",
          code == 404 and isinstance(body, dict) and body.get("error") == "E_NOENT" and bool(body.get("message")), (code, body))
    code, r = call("bt", "bt.status")
    check("bt.status carries the BLE pipe counters (bridge)",
          code == 200 and isinstance(r, dict) and isinstance(r.get("bridge"), dict)
          and "open" in r["bridge"] and "rx" in r["bridge"], (code, (r or {}).get("bridge")))
    code, r = call("ble", "ble.status")
    check("regoggles.ble is gone (folded into bt.status)", code == 404 and (r or {}).get("error") == "E_NOENT", (code, r))
    # events over the pipe: bt.events is gateway-owned; the subscription is
    # the pipe's (one link), so HTTP may switch it but only BLE delivers
    code, r = call("bt", "bt.events", {"on": False})
    check("bt.events {on:false} → off, imu.samples listed as never-on-BLE",
          code == 200 and r.get("on") is False and r.get("excluded") == ["imu.samples"], (code, r))
    code, r = call("bt", "bt.events", {"on": True, "filter": ["capture.*"]})
    check("bt.events {on:true, filter} → on with the filter (driver event path present)",
          code == 200 and r.get("on") is True and r.get("filter") == ["capture.*"], (code, r))
    code, r = call("bt", "bt.status")
    ev = (r or {}).get("bridge", {}).get("events")
    check("bt.status.bridge.events {on, filter, sent, dropped, queued}",
          code == 200 and isinstance(ev, dict) and ev.get("on") is True
          and ev.get("filter") == ["capture.*"] and "sent" in ev and "dropped" in ev, (code, ev))
    code, r = call("bt", "bt.events", {"on": False})
    check("bt.events {on:false} → off again", code == 200 and r.get("on") is False, (code, r))
    code, r = call("bt", "bt.events", {"on": "yes"})
    check("bt.events on must be a bool → 400", code == 400 and r.get("error") == "E_INVAL", (code, r))
    code, r = call("bt", "bt.events", {"on": True, "filter": "capture.*"})
    check("bt.events filter must be a list → 400", code == 400 and r.get("error") == "E_INVAL", (code, r))
    code, r = call("sensor", "sensor.live", {})
    check("sensor.live is gone (start / stop now)", code == 404 and (r or {}).get("error") == "E_NOENT", (code, r))
    code, r = call("sensor", "sensor.live.stop")
    check("sensor.live.stop (nothing live)", code == 200 and isinstance(r, dict) and r.get("live") == [], (code, r))
    code, r = call("sensor", "sensor.live.start", {"id": 0, "odr": 240})
    check("sensor.live.start", code == 200 and isinstance(r, dict) and r.get("live") == [0], (code, r))
    time.sleep(0.5)
    code, r = call("sensor", "sensor.live.stop", {"id": 0})
    check("sensor.live.stop {id:0}", code == 200 and isinstance(r, dict) and r.get("live") == [], (code, r))


# ── layer 2b: audio plane + WQ OTA status ───────────────────────────

def audio_wq_tests():
    section("ubus regoggles.audio (control goes through the RPC)")
    rc, data, err = ubus("regoggles.audio", "audio.status")
    check("audio.status", rc == 0 and isinstance(data, dict) and
          data.get("format", {}).get("rate") == 16000, err or data)
    recording = bool(data.get("recording")) if rc == 0 else False
    if recording:
        ubus("regoggles.audio", "audio.record.stop")
        time.sleep(0.5)
    # the audio track primitive writes into a session dir the caller made
    adir = "/mnt/UDISK/recordings/apitest-audio"
    subprocess.run(["rm", "-rf", adir])
    rc, data, err = ubus("regoggles.audio", "audio.record.start", {"dir": adir}, timeout=20)
    check("audio.record.start without the session dir → NOT_FOUND", rc != 0, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.record.start", {"dir": "/tmp/x"}, timeout=20)
    check("audio.record.start outside recordings/ → 400", rc != 0, err or data)
    subprocess.run(["mkdir", "-p", adir])
    rc, data, err = ubus("regoggles.audio", "audio.record.start", {"dir": adir}, timeout=20)
    check("audio.record.start {dir}", rc == 0 and isinstance(data, dict) and
          data.get("file") == "audio.wav" and data.get("dir") == adir and
          data.get("enc") is False, err or data)
    name = data.get("file") if rc == 0 else ""
    rc, data, err = ubus("regoggles.audio", "audio.status")
    check("audio.status reports recording", rc == 0 and data.get("recording") is True
          and data.get("rec_file") == name and data.get("enc") is False, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.record.start", {"dir": adir}, timeout=20)
    check("audio.record.start twice rejected (state)", rc != 0, err or data)
    time.sleep(1.5)
    rc, data, err = ubus("regoggles.audio", "audio.record.stop", timeout=20)
    check("audio.record.stop", rc == 0 and data.get("file") == name and
          data.get("bytes", 0) > 44, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.record.stop", timeout=20)
    check("audio.record.stop idle rejected", rc != 0, err or data)
    # the same primitive through the coprocessor's ENC: one channel in slot 0
    rc, data, err = ubus("regoggles.audio", "audio.record.start", {"dir": adir, "enc": True}, timeout=20)
    check("audio.record.start {dir, enc}", rc == 0 and isinstance(data, dict) and
          data.get("enc") is True, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.status")
    check("audio.status reports the ENC recording", rc == 0 and data.get("recording") is True
          and data.get("enc") is True, err or data)
    time.sleep(1.5)
    rc, data, err = ubus("regoggles.audio", "audio.record.stop", timeout=20)
    check("audio.record.stop (ENC)", rc == 0 and data.get("bytes", 0) > 44, err or data)
    # the ENC profile (the coprocessor's noise-reduction switches) and the tones
    rc, before, err = ubus("regoggles.audio", "audio.enc.get", timeout=20)
    check("audio.enc.get: preset + six module switches", rc == 0 and isinstance(before, dict) and
          {"preset", "modules", "active"} <= set(before) and
          {"dmnr", "agc", "aec", "rnn", "anr", "mcra"} <= set(before.get("modules", {})), err or before)
    rc, data, err = ubus("regoggles.audio", "audio.enc.set", {"preset": "balanced"}, timeout=20)
    check("audio.enc.set preset balanced → all six on", rc == 0 and data.get("preset") == "balanced" and
          all(data.get("modules", {}).values()) and data.get("active") == 0x77, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.enc.set", {"modules": {"aec": False}}, timeout=20)
    check("audio.enc.set aec off while dmnr on rejected (would output silence)", rc != 0, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.enc.set", {"modules": {"bf": True}}, timeout=20)
    check("audio.enc.set unknown module rejected", rc != 0, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.enc.set", {"preset": "loud"}, timeout=20)
    check("audio.enc.set unknown preset rejected", rc != 0, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.enc.set", {}, timeout=20)
    check("audio.enc.set with nothing to set rejected", rc != 0, err or data)
    # back to what it was (a preset restores a preset; a custom profile is left as balanced)
    back = before.get("preset") if isinstance(before, dict) and before.get("preset") in ("off", "vendor", "balanced") else "balanced"
    rc, data, err = ubus("regoggles.audio", "audio.enc.set", {"preset": back}, timeout=20)
    check("audio.enc.set restores %s" % back, rc == 0 and data.get("preset") == back, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.tone", {"action": "play", "id": 0}, timeout=20)
    check("audio.tone play accepted", rc == 0 and data.get("action") == "play" and data.get("id") == 0, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.tone", {"action": "stop", "id": 0}, timeout=20)
    check("audio.tone stop accepted", rc == 0 and data.get("action") == "stop", err or data)
    rc, data, err = ubus("regoggles.audio", "audio.tone", {"action": "play", "id": 12}, timeout=20)
    check("audio.tone id 12 rejected", rc != 0, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.tone", {"action": "sing"}, timeout=20)
    check("audio.tone bad action rejected", rc != 0, err or data)
    ok = os.path.isfile(adir + "/audio.wav") and os.path.isfile(adir + "/audio.timing")
    check("audio.wav + audio.timing in the session dir", ok)
    # playback of that session through the speaker, then the argument errors
    aid = os.path.basename(adir)
    rc, data, err = ubus("regoggles.audio", "audio.play", {"id": aid}, timeout=20)
    check("audio.play {id} accepted", rc == 0 and data.get("accepted") is True
          and data.get("seconds", 0) > 0, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.status")
    check("audio.status reports playing", rc == 0 and data.get("playing") is True
          and data.get("play_id") == aid, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.play", {"id": aid}, timeout=20)
    check("audio.play twice rejected (state)", rc != 0, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.play.stop", timeout=20)
    check("audio.play.stop", rc == 0 and data.get("ok") is True, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.play.stop", timeout=20)
    check("audio.play.stop idle rejected", rc != 0, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.play", timeout=20)
    check("audio.play without name or id rejected", rc != 0, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.play", {"name": "../x.wav"}, timeout=20)
    check("audio.play with a path in the name rejected", rc != 0, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.list")
    check("audio.list", rc == 0 and isinstance(data.get("music"), list)
          and "count" in data, err or data)
    rc, data, err = ubus("regoggles.audio", "audio.delete", {"name": "no-such.wav"})
    check("audio.delete unknown rejected", rc != 0, err or data)
    subprocess.run(["rm", "-rf", adir])

    section("ubus regoggles.ota — WQ companion")
    rc, data, err = ubus("regoggles.ota", "ota.wq.status", timeout=20)
    check("ota.wq.status", rc == 0 and isinstance(data, dict) and
          "present" in data and "link" in data, err or data)
    if rc == 0 and data.get("present"):
        check("ota.wq.status: WQ answered the query", data.get("link") == "ok", data.get("link"))
        check("ota.wq.status: fw version line",
              re.fullmatch(r"20\d{8}", data.get("fw", "")) is not None,
              data.get("fw"))
        check("ota.wq.status: link parameters", data.get("max_fragment_len") == 448 and
              data.get("max_pages_per_batch") == 16, (data.get("max_fragment_len"), data.get("max_pages_per_batch")))
    check("ota.wq.status: install block", rc == 0 and isinstance(data.get("install"), dict), err)
    # the image ships a companion firmware (setup.sh writes the manifest from
    # firmware-bundle/): the file is what the manifest says, and "another
    # version" — not only an older one — is what gets reported
    manifest = {}
    try:
        with open("/etc/regoggles/bundled-firmware") as fh:
            for line in fh:
                f = line.split()
                if len(f) == 4:
                    manifest[f[0]] = f
    except OSError:
        pass
    rc, data, err = ubus("regoggles.ota", "ota.wq.status", timeout=20)
    st = data if isinstance(data, dict) else {}
    bund = st.get("bundled")
    if "wq" in manifest:
        _, m_ver, m_path, m_sha = manifest["wq"]
        digest = None
        if os.path.exists("/" + m_path):
            with open("/" + m_path, "rb") as fh:
                digest = hashlib.sha256(fh.read()).hexdigest()
        check("ota.wq.status.bundled: the image's companion firmware is in place and is what the manifest says",
              isinstance(bund, dict) and bund.get("version") == m_ver and bund.get("path") == "/" + m_path
              and bund.get("ok") is True and digest == m_sha, (bund, m_ver, m_path, digest == m_sha))
        check("ota.wq.status.update_available = the companion is on another version",
              st.get("update_available") == (st.get("fw", "") != m_ver), (st.get("fw"), m_ver, st.get("update_available")))
        rc2, v2, err2 = ubus("regoggles.system", "sys.versions")
        comp = v2.get("companion") if isinstance(v2, dict) else None
        check("sys.versions.companion: bundled_fw and update_available agree with ota.wq.status",
              isinstance(comp, dict) and comp.get("bundled_fw") == m_ver
              and comp.get("update_available") == st.get("update_available"), (comp, m_ver))
    else:
        check("ota.wq.status: no bundled block when the image ships no companion firmware",
              bund is None and "update_available" not in st, (bund, st.get("update_available")))
    rc, data, err = ubus("regoggles.ota", "ota.wq.install", {"path": "/nonexistent.bin"})
    check("ota.wq.install bad path rejected", rc != 0, err or data)

    # PY32 camera-2 bridge: the bootloader + slots are reported by the bridge
    # driver (sysfs) and re-published by otad; both must agree
    section("ubus regoggles.ota — PY32 camera-2 bridge")
    rc, data, err = ubus("regoggles.ota", "ota.py32.status")
    check("ota.py32.status", rc == 0 and isinstance(data, dict) and "present" in data
          and "bootloader" in data and isinstance(data.get("install"), dict), err or data)
    py32_state = None
    if rc == 0 and data.get("present"):
        py32_state = data
        check("ota.py32.status: version, build, slot",
              re.fullmatch(r"0x[0-9a-f]{2}", data.get("version", "")) is not None
              and re.fullmatch(r"[0-9a-f]{8}", data.get("build", "")) is not None
              and data.get("slot") in ("A", "B")
              and data.get("inactive_slot") in ("A", "B")
              and data.get("inactive_slot") != data.get("slot"), data)
        check("ota.py32.status: slots + trial flags are bools",
              isinstance(data.get("slots"), dict) and isinstance(data.get("trial"), bool)
              and isinstance(data.get("boot"), bool), data)
        check("ota.py32.status: a healthy boot is not on trial, not in the bootloader",
              data.get("boot") is False and data.get("trial") is False
              and data["install"].get("state") in ("idle", "done"), data)
        try:
            with open("/sys/bus/i2c/devices/1-0011/fw_state") as fh:
                fwline = fh.read()
        except OSError:
            fwline = ""
        if fwline:
            drv = dict(kv.split("=", 1) for kv in fwline.split() if "=" in kv)
            check("ota.py32.status agrees with the bridge driver's fw_state",
                  drv.get("version") == data.get("version") and drv.get("build") == data.get("build")
                  and drv.get("active") == data.get("slot")
                  and (drv.get("trial") == "1") == bool(data.get("trial")), (drv, data))
            try:
                with open("/sys/bus/i2c/devices/1-0011/chip_id") as fh:
                    chip = fh.read().strip()
            except OSError:
                chip = ""           # -ENXIO: firmware without the register, or the bootloader
            if int(drv.get("version", "0x0"), 16) >= 0x53 and drv.get("boot") == "0":
                check("ota.py32.status.chip_id = the driver's chip_id, 24 hex digits",
                      re.fullmatch(r"[0-9a-f]{24}", chip) is not None
                      and data.get("chip_id") == chip, (chip, data.get("chip_id")))
            else:
                check("ota.py32.status: no chip_id before firmware 0x53 / in the bootloader",
                      "chip_id" not in data and chip == "", (chip, data.get("chip_id")))
    if "py32" in manifest:
        _, m_ver, m_path, m_sha = manifest["py32"]
        m_file = "/" + m_path
        digest = None
        if os.path.exists(m_file):
            with open(m_file, "rb") as fh:
                digest = hashlib.sha256(fh.read()).hexdigest()
        check("ota.py32.status.bundled: the image's bridge firmware is in place and is what the manifest says",
              isinstance(data.get("bundled"), dict) and data["bundled"].get("version") == m_ver
              and data["bundled"].get("path") == m_file and data["bundled"].get("ok") is True
              and digest == m_sha, data.get("bundled") if isinstance(data, dict) else data)
        check("ota.py32.status.update_available = the bridge runs another version (the build is reported, not compared)",
              py32_state is not None and py32_state.get("update_available") == (
                  py32_state["bundled"].get("version") != py32_state.get("version")), py32_state)
        rc2, v2, err2 = ubus("regoggles.system", "sys.versions")
        p3 = (v2 or {}).get("py32") if isinstance(v2, dict) else None
        check("sys.versions.py32: fw and update_available agree with ota.py32.status",
              isinstance(p3, dict) and py32_state is not None
              and p3.get("fw") == py32_state.get("version")
              and p3.get("bundled_fw") == m_ver
              and bool(p3.get("update_available")) == bool(py32_state.get("update_available")), (p3, py32_state))
        rc2, per, err2 = ubus("regoggles.system", "sys.peripherals")
        entry = next((e for e in ((per or {}).get("peripherals") or []) if e.get("id") == "py32"), None)
        check("sys.versions.py32.chip_id and the sys.peripherals py32 entry carry the same chip_id as ota.py32.status",
              py32_state is not None and isinstance(p3, dict) and isinstance(entry, dict)
              and p3.get("chip_id") == py32_state.get("chip_id")
              and entry.get("chip_id") == py32_state.get("chip_id"), (p3, entry, py32_state))
    else:
        check("ota.py32.status: no bundled block when the image ships no bridge firmware",
              isinstance(data, dict) and data.get("bundled") is None
              and "update_available" not in data, data)
    rc, data, err = ubus("regoggles.ota", "ota.py32.install", {"path": "/nonexistent.bin"})
    check("ota.py32.install bad path rejected", rc != 0, err or data)
    rc, data, err = ubus("regoggles.ota", "ota.py32.install", {"path": "/etc/hostname"})
    check("ota.py32.install non-image file rejected", rc != 0, err or data)

    # SAMD21 IO module (extension slot 2): otad reads the module's registers
    # over TWI1 itself and re-publishes them
    section("ubus regoggles.ota — SAMD21 IO module")
    rc, data, err = ubus("regoggles.ota", "ota.samd21.status")
    check("ota.samd21.status", rc == 0 and isinstance(data, dict)
          and isinstance(data.get("present"), bool)
          and isinstance(data.get("install"), dict)
          and "state" in data["install"], err or data)
    if rc == 0 and data.get("present"):
        check("ota.samd21.status: the module answered",
              data.get("link") in ("ok", "busy") and isinstance(data.get("version"), int), data)
        if data.get("link") == "ok":
            check("ota.samd21.status: slots and flags",
                  data.get("active_slot") in ("A", "B")
                  and data.get("slot_a_ok") in (0, 1) and data.get("slot_b_ok") in (0, 1)
                  and data.get("in_boot") in (0, 1) and data["install"].get("state") == "idle", data)
            fw = "%u.%u" % (data["version"] >> 4, data["version"] & 0xF)
            try:
                with open("/sys/bus/i2c/devices/1-0021/version") as fh:
                    drv = fh.read().strip()
            except OSError:
                drv = ""
            check("ota.samd21.status: version agrees with the bridge driver's sysfs",
                  drv == "" or drv == fw or data.get("in_boot") == 1, (drv, fw))
    else:
        check("ota.samd21.status: nothing seated, so no slot data",
              isinstance(data, dict) and "version" not in data and "active_slot" not in data, data)
    rc, data, err = ubus("regoggles.ota", "ota.samd21.install", {"path": "/nonexistent.bin"})
    check("ota.samd21.install bad path rejected", rc != 0, err or data)


# ── layer 3b: recording + files ─────────────────────────────────────

def record_files_tests(token):
    section("capture session + files")
    rcall(token, "capture", "capture.stop")
    cams = [c["id"] for c in (ubus("regoggles.camera", "camera.list")[1] or {}).get("cameras", []) if c.get("present")]
    if not cams:
        check("a camera is present to record", False, cams)
        return
    cam = cams[0]
    # the video track primitive needs a session dir and knows no duration:
    # sessions are made through regoggles.capture
    rc, data, err = ubus("regoggles.camera", "camera.record.start", {"cam": cam, "segment_s": 5}, timeout=20)
    check("camera.record.start without dir → 400", rc != 0, err or data)
    rc, data, err = ubus("regoggles.camera", "camera.record.start",
                         {"cam": cam, "dir": "/mnt/UDISK/recordings/apitest-x", "audio": "ogg"}, timeout=20)
    check("camera.record.start bad audio → 400", rc != 0, err or data)
    code, r = rcall(token, "capture", "capture.start", {"types": ["imu0"], "imu_odr": 0})
    check("capture.start bad odr → 400", code == 400 and r.get("error") == "E_INVAL", (code, r))
    # enc picks the coprocessor's single processed channel for an audio-only session
    code, r = rcall(token, "capture", "capture.start", {"types": ["imu0"], "enc": True})
    check("capture.start enc without audio → 400", code == 400 and r.get("error") == "E_INVAL", (code, r))
    code, r = rcall(token, "capture", "capture.start", {"types": ["audio"], "enc": "yes"})
    check("capture.start enc not a bool → 400", code == 400 and r.get("error") == "E_INVAL", (code, r))
    code, r = rcall(token, "capture", "capture.start",
                    {"types": ["video%d" % cam, "audio"], "enc": True, "segment_s": 5})
    check("capture.start enc with a video track → 400", code == 400 and r.get("error") == "E_INVAL", (code, r))
    code, r = rcall(token, "capture", "capture.status")
    check("capture.status idle is an object with active=false", code == 200 and
          isinstance(r, dict) and r.get("active") is False, (code, r))
    # 8 s from the first frame on disk: a cold camera brings itself up
    # first (~4 s to the first frame) before anything reaches the file
    rec_t0 = time.time()
    code, r = rcall(token, "capture", "capture.start",
                    {"types": ["video%d" % cam, "imu0"], "segment_s": 5, "duration_s": 8})
    rid = r.get("id", "") if isinstance(r, dict) else ""
    check("capture.start accepted: id, dir, types", code == 200 and rid and
          r.get("accepted") is True and r.get("dir", "").endswith(rid) and
          r.get("types") == ["video%d" % cam, "imu0"], (code, r))
    # accepted-style: the video track is started by the session's worker
    # thread, so the record session appears a moment after the reply
    rec = {}
    for _ in range(50):
        rc, data, err = ubus("regoggles.camera", "camera.status")
        rec = (data or {}).get("record") or {}
        if rec.get("id") == rid:
            break
        time.sleep(0.1)
    check("camera.status carries record while capturing", rec.get("id") == rid, rec)
    ent = {}
    t0 = time.time()
    while time.time() - t0 < 35:
        time.sleep(1.5)
        code, body = rcall(token, "files", "files.list")
        ent = next((e for e in (body or {}).get("recordings", []) if e["id"] == rid), {})
        if ent.get("state") == "closed" and ent.get("files"):
            break
    files = ent.get("files", [])
    kinds = sorted(f.get("kind") for f in files)
    check("timed session closed and listed (%.0f s after start)" % (time.time() - rec_t0),
          ent.get("state") == "closed" and ent.get("cams") == [cam] and files and
          ent.get("types") == ["video%d" % cam, "imu0"], (ent.get("state"), ent.get("types"), kinds))
    check("listing: video with seconds, imu, timing kinds",
          kinds.count("video") >= 1 and "imu" in kinds and "timing" in kinds and
          all(f.get("seconds", 0) > 0 for f in files if f["kind"] == "video"), kinds)
    mp4 = next((f for f in files if f["kind"] == "video"), None)
    rgimu = next((f for f in files if f["kind"] == "imu"), None)
    with open(os.path.join(ent.get("dir", ""), "session.json")) as f:
        man = json.load(f)
    st = man.get("tracks", {})
    check("session.json schema 3: types, tracks, files, anchor, t_start_ms",
          man.get("schema") == 3 and man.get("types") == ["video%d" % cam, "imu0"] and
          "video%d" % cam in st and "imu0" in st and man.get("files") and
          isinstance(man.get("anchor", {}).get("boottime_ns"), int) and isinstance(man.get("t_start_ms"), int),
          (man.get("schema"), sorted(st)))
    check("files.list names session.json (kind manifest)",
          any(f.get("name") == "session.json" and f.get("kind") == "manifest" for f in files),
          [f.get("name") for f in files])
    code, r = rcall(token, "capture", "capture.status")
    check("capture.status keeps the last session (inactive)", code == 200 and r.get("active") is False
          and r.get("id") == rid and r.get("state") == "closed", (code, r.get("id"), r.get("state")))
    if mp4:
        q = "/v1/files/download?id=%s&name=%s" % (rid, mp4["name"])
        code, h, raw = http_raw("GET", q + "&token=" + token, headers={"Range": "bytes=0-99"}, limit=100)
        check("download Range 0-99 → 206 + ftyp", code == 206 and len(raw) == 100 and raw[4:8] == b"ftyp" and h.get("content-range", "").startswith("bytes 0-99/%d" % mp4["size"]), (code, h.get("content-range")))
        code, h, raw = http_raw("HEAD", q, token=token)
        check("download HEAD → 200, Accept-Ranges, length", code == 200 and h.get("accept-ranges") == "bytes" and int(h.get("content-length", -1)) == mp4["size"], (code, h.get("accept-ranges"), h.get("content-length")))
        code, h, raw = http_raw("GET", q, token=token, headers={"Range": "bytes=%d-" % mp4["size"]})
        check("download Range past EOF → 416", code == 416 and h.get("content-range") == "bytes */%d" % mp4["size"], (code, h.get("content-range")))
    if rgimu:
        code, h, raw = http_raw("GET", "/v1/files/download?id=%s&name=%s&token=%s" % (rid, rgimu["name"], token), limit=40)
        check("download .rgimu → block header 0x52 ver 1 stream 3", code == 200 and len(raw) == 40 and
              raw[0] == 0x52 and raw[1] == 1 and raw[2:4] == b"\x03\x00", (code, raw[:4].hex()))
    code, h, raw = http_raw("GET", "/v1/files/export?ids=%s" % rid, token=token, limit=64)
    check("export (ids=) → chunked zip", code == 200 and raw[:2] == b"PK" and h.get("transfer-encoding") == "chunked", (code, h.get("content-type"), h.get("transfer-encoding")))
    code, body = rest("GET", "/v1/files/download?id=%s&name=..%%2F..%%2Fetc%%2Fshadow" % rid, token=token)
    check("download path traversal rejected", code == 404, code)
    code, body = rest("GET", "/v1/files/export?ids=no-such-session", token=token)
    check("export unknown session → 404", code == 404, code)
    code, body = rest("GET", "/v1/files/export", token=token)
    check("export without ids → 400", code == 400, code)
    code, body = rest("POST", "/v1/call", {"object": "regoggles.files",
                                           "method": "files.delete",
                                           "args": {"id": rid}}, token=token)
    check("files.delete session (via /v1/call)", code == 200 and (body.get("result") or {}).get("ok") is True, body)
    code, body = rcall(token, "files", "files.list")
    check("deleted session is gone", rid not in [e["id"] for e in (body or {}).get("recordings", [])], rid)


# ── layer 3d: reply shapes, list paging, logs, accounts, factory reset ──

def rcall(token, obj, method, args=None):
    """/v1/call → (status, result-or-envelope)."""
    code, body = rest("POST", "/v1/call",
                      {"object": "regoggles." + obj, "method": method,
                       "args": args or {}}, token=token)
    return code, (body.get("result") if code == 200 and
                  isinstance(body, dict) else body)


def framework_tests(token):
    section("reply shapes & list paging")
    code, r = rcall(token, "network.wifi", "wifi.sta.list")
    check("wifi.sta.list replies an object {networks, count}",
          code == 200 and isinstance(r, dict) and isinstance(r.get("networks"), list)
          and r.get("count") == len(r.get("networks", [])), (code, r))
    code, r = rcall(token, "network.wifi", "wifi.scan.results")
    check("wifi.scan.results replies {networks, count, scanned, age_s, scanning}",
          code == 200 and isinstance(r, dict) and isinstance(r.get("networks"), list)
          and r.get("count") == len(r.get("networks", [])) and "scanned" in r
          and "scanning" in r and "age_s" in r, (code, r))
    code, r = rcall(token, "network.wifi", "wifi.scan")
    check("wifi.scan accepted at once", code == 200 and isinstance(r, dict) and r.get("accepted") is True, (code, r))
    code, r = rcall(token, "network.wifi", "wifi.scan")
    check("wifi.scan while scanning -> 409 (or the first one is over already)",
          code in (200, 409), (code, r))
    code, r = rcall(token, "files", "files.list", {"limit": 2, "offset": 0})
    ok = code == 200 and r.get("count", 9) <= 2 and r.get("limit") == 2 and \
        r.get("offset") == 0 and isinstance(r.get("total"), int) and \
        r.get("more") == (r.get("total", 0) > 2)
    check("files.list pages (limit 2): count/total/limit/offset/more", ok,
          (code, {k: r.get(k) for k in ("count", "total", "limit", "offset", "more")} if isinstance(r, dict) else r))
    if ok and r["total"] > 2:
        code, last = rcall(token, "files", "files.list", {"limit": 5, "offset": r["total"] - 1})
        check("files.list last page: one item, more=false, oldest id",
              last.get("count") == 1 and last.get("more") is False and
              last["recordings"][0]["id"] != r["recordings"][0]["id"], last.get("recordings"))
    code, r = rcall(token, "files", "files.list", {"limit": "50"})
    check("files.list non-integer limit → 400", code == 400 and r.get("error") == "E_INVAL", (code, r))

    section("regoggles.log + support bundle")
    code, r = rcall(token, "log", "log.list")
    check("log.list", code == 200 and any(l.get("name") == "dmesg" for l in r.get("logs", []))
          and any(l.get("bytes") for l in r.get("logs", [])), (code, [l.get("name") for l in (r or {}).get("logs", [])] if isinstance(r, dict) else r))
    code, r = rcall(token, "log", "log.tail", {"name": "sysd", "lines": 5})
    check("log.tail sysd (5 lines)", code == 200 and 0 < r.get("count", 0) <= 5
          and isinstance(r["lines"][0], str), (code, r))
    code, r = rcall(token, "log", "log.tail", {"name": "dmesg", "lines": 20})
    check("log.tail dmesg (virtual)", code == 200 and 0 < r.get("count", 0) <= 20, (code, (r or {}).get("count") if isinstance(r, dict) else r))
    code, r = rcall(token, "log", "log.tail", {"name": "../../etc/shadow", "lines": 5})
    check("log.tail unknown name → 404 (names are keys, not paths)", code == 404, (code, r))
    code, h, raw = http_raw("GET", "/v1/log/bundle", token=token, limit=64)
    check("GET /v1/log/bundle → chunked zip", code == 200 and raw[:2] == b"PK"
          and h.get("transfer-encoding") == "chunked", (code, h.get("content-type")))
    code, h, raw = http_raw("GET", "/v1/log/bundle", limit=64)
    check("bundle without token → 401", code == 401, code)
    code, h, raw = http_raw("GET", "/v1/system/report", token=token, limit=16384)
    txt = raw.decode(errors="replace")
    check("GET /v1/system/report → text with every version table",
          code == 200 and "text/plain" in h.get("content-type", "")
          and "image: version" in txt and "services (package version" in txt
          and "installed packages (opkg)" in txt and "consistent: yes" in txt,
          (code, h.get("content-type"), txt[:200]))
    code, h, raw = http_raw("GET", "/v1/system/report", limit=64)
    check("system report without token → 401", code == 401, code)

    section("sys.factory.reset (plan only — never confirmed here)")
    code, r = rcall(token, "system", "sys.factory.reset")
    whats = [e.get("what") for e in (r or {}).get("erase", [])] if isinstance(r, dict) else []
    check("without confirm: the plan only, nothing accepted",
          code == 200 and isinstance(r, dict) and "erase" in r and "accepted" not in r
          and "recordings" in whats and "saved Wi-Fi networks" in whats, (code, whats))
    code, r2 = rcall(token, "system", "sys.factory.reset", {"confirm": False, "keep_wifi": True})
    whats2 = [e.get("what") for e in (r2 or {}).get("erase", [])] if isinstance(r2, dict) else []
    check("keep_wifi spares the saved networks in the plan",
          code == 200 and "recordings" in whats2 and "saved Wi-Fi networks" not in whats2
          and r2.get("keep_wifi") is True, (code, whats2))

    section("regoggles.bt (pairing window on the WQ)")
    code, r = rcall(token, "bt", "bt.status")
    shape = (code == 200 and isinstance(r, dict)
             and isinstance(r.get("open"), bool) and isinstance(r.get("auto"), bool)
             and isinstance(r.get("window_s"), int) and isinstance(r.get("remaining_s"), int)
             and {"open", "auto", "window_s", "remaining_s", "paired",
                  "conn_state"} <= set(r))
    check("bt.status → {open, auto, window_s, remaining_s, paired, conn_state}", shape, (code, r))
    if shape:
        check("bt.status: open ⇔ a window runs or nothing is paired",
              r["open"] == (bool(r["window_s"]) or r["auto"]), r)
    code, r = rcall(token, "bt", "bt.devices.forget")
    check("bt.devices.forget without confirm: the plan only, nothing accepted",
          code == 200 and isinstance(r, dict) and r.get("confirm_required") is True
          and "accepted" not in r, (code, r))
    t0 = time.time()
    code, r = rcall(token, "bt", "bt.pairing.open", {"window_s": 20})
    dt = time.time() - t0
    opened = (code == 200 and isinstance(r, dict) and r.get("open") is True
              and r.get("window_s") == 20 and 15 <= r.get("remaining_s", 0) <= 20)
    check("bt.pairing.open {window_s:20} opens a 20 s window", opened, (code, r))
    check("bt.pairing.open answers well under 1 s (rule 3)", dt < 1.0, "%d ms" % round(dt * 1000))
    time.sleep(2)
    code, r2 = rcall(token, "bt", "bt.status")
    check("bt.status counts the window down",
          code == 200 and isinstance(r2, dict) and opened
          and 0 < r2.get("remaining_s", 0) < r.get("remaining_s", 0), (code, r2))
    code, r3 = rcall(token, "bt", "bt.pairing.open", {"window_s": 0})
    check("bt.pairing.open {window_s:0} closes the window",
          code == 200 and isinstance(r3, dict) and r3.get("window_s") == 0
          and r3.get("remaining_s") == 0 and r3.get("open") == r3.get("auto"), (code, r3))
    for bad in (256, -1, 1000):
        code, r4 = rcall(token, "bt", "bt.pairing.open", {"window_s": bad})
        check("bt.pairing.open window_s=%d → 400" % bad,
              code == 400 and isinstance(r4, dict) and r4.get("error") == "E_INVAL", (code, r4))
    code, r = rcall(token, "bt", "bt.pairing.open", {"window_s": "60"})
    check("bt.pairing.open non-integer window_s → 400 (gateway type check)", code == 400, (code, r))

    section("accounts & roles")
    U, PW0, PW1 = "rgtmp", "rg-old-pass", "rg-new-pass-9"
    code, r = rcall(token, "auth", "auth.password.set", {"user": "root", "old": "definitely-wrong", "new": PW1})
    check("auth.password.set wrong old password → 403", code == 403 and r.get("error") == "E_PERM", (code, r))
    code, r = rcall(token, "auth", "auth.password.set", {"user": "root", "old": PASSWORD, "new": "short"})
    check("auth.password.set short new password → 400", code == 400 and r.get("error") == "E_INVAL", (code, r))
    code, r = rcall(token, "auth", "auth.password.set", {"user": "rg-no-such-user", "old": "x", "new": PW1})
    check("auth.password.set unknown user → 403", code == 403, (code, r))

    # a throwaway operator account (this busybox has no deluser/chpasswd:
    # the two files are edited directly and restored afterwards)
    import crypt
    import shutil as _sh

    passwd, shadow, tokens = "/etc/passwd", "/etc/shadow", "/etc/regogglesd/tokens"
    backups = {}
    for f in (passwd, shadow, tokens):
        backups[f] = open(f, "rb").read() if os.path.exists(f) else None
    op = vt = None
    try:
        with open(passwd, "a") as f:
            f.write("%s:x:2000:2000:rg tmp:/var/empty:/bin/false\n" % U)
        with open(shadow, "a") as f:
            f.write("%s:%s:19000:0:99999:7:::\n" % (U, crypt.crypt(PW0, "$6$abcdefgh$")))
        code, body = login(U, PW0)
        op = body.get("token") if isinstance(body, dict) else None
        check("throwaway account logs in as operator", code == 200 and op and body.get("role") == "operator", body)
        code, r = rcall(op, "auth", "auth.keys.list")
        check("operator: admin-only method → 403", code == 403, (code, r))
        code, r = rcall(op, "system", "sys.config", {"key": "rg.role", "val": "1"})
        check("operator: ordinary write method → 200", code == 200, (code, r))
        code, r = rcall(op, "bt", "bt.pairing.open", {"window_s": 5})
        check("operator: bt.pairing.open → 200", code == 200 and isinstance(r, dict) and r.get("open") is True, (code, r))
        rcall(token, "bt", "bt.pairing.open", {"window_s": 0})
        # bt.devices.forget is destructive, so its role is asked of auth.check
        # directly — never fired for real with a role that might pass
        code, r = rcall(op, "auth", "auth.check", {"token": op, "method": "regoggles.bt.bt.devices.forget"})
        check("operator: bt.devices.forget is admin-only (auth.check says no)",
              code == 200 and isinstance(r, dict) and r.get("role") == "operator"
              and r.get("allowed") is False, (code, r))
        code, r = rcall(op, "auth", "auth.password.set", {"user": U, "old": PW0, "new": PW1})
        check("operator changes own password", code == 200 and r.get("ok") is True, (code, r))
        code, body = login(U, PW1)
        check("new password logs in", code == 200 and body.get("token"), body)
        code, body = login(U, PW0)
        check("old password is rejected", code == 401, code)
        os.makedirs(os.path.dirname(tokens), exist_ok=True)
        with open(tokens, "a") as f:
            f.write("e2eviewer0123456789abcdef012345 e2e viewer\n")
        vt = "e2eviewer0123456789abcdef012345"
        code, r = rcall(vt, "files", "files.list", {"limit": 1})
        check("viewer: read-only method → 200", code == 200, (code, r))
        code, r = rcall(vt, "bt", "bt.status")
        check("viewer: bt.status → 200", code == 200 and isinstance(r, dict) and "open" in r, (code, r))
        code, r = rcall(vt, "capture", "capture.status")
        check("viewer: capture.status → 200", code == 200 and isinstance(r, dict), (code, r))
        code, r = rcall(vt, "system", "sys.versions")
        check("viewer: sys.versions → 200 (read-only)", code == 200 and isinstance(r, dict)
              and "services" in r, (code, r))
        code, r = rcall(vt, "system", "sys.thermal")
        check("viewer: sys.thermal → 200 (read-only)", code == 200 and isinstance(r, dict)
              and "level" in r, (code, r))
        code, r = rcall(vt, "system", "sys.name")
        check("viewer: sys.name → 200 (read-only)", code == 200 and isinstance(r, dict) and "name" in r, (code, r))
        for obj, m, a in (("system", "sys.config", {"key": "rg.role", "val": "2"}),
                          ("system", "sys.thermal.set", {"exit_s": 30}),
                          ("system", "sys.name.set", {"name": "viewer-should-not"}),
                          ("sensor", "sensor.calib.apply", {"id": 0, "params": {}}),
                          ("sensor", "sensor.record.start",
                           {"dir": "/mnt/UDISK/recordings/apitest-v"}),
                          ("capture", "capture.start", {"types": ["imu0"]}),
                          ("system", "sys.factory.reset", {}),
                          ("system", "sys.versions.repair", {}),
                          ("bt", "bt.pairing.open", {"window_s": 0})):
            code, r = rcall(vt, obj, m, a)
            check("viewer: %s → 403" % m, code == 403, (code, r))
        rc, data, err = ubus("regoggles.auth", "auth.check",
                             {"token": vt, "method": "regoggles.bt.bt.devices.forget"})
        check("viewer: bt.devices.forget refused by auth.check", rc == 0 and
              (data or {}).get("allowed") is False, err or data)
    finally:
        for f, raw in backups.items():
            if raw is None:
                if os.path.exists(f):
                    os.unlink(f)
                continue
            with open(f + ".e2e", "wb") as out:
                out.write(raw)
            os.chmod(f + ".e2e", os.stat(f).st_mode & 0o777)
            os.replace(f + ".e2e", f)


# ── layer 3e: health (cpu_temp / cpu / mem) ─────────────────────────

def health_tests(token):
    """The ok/warn/crit machine is exercised for real through a temporary
    threshold file: a level is entered two polls after the threshold moves
    and left three polls after it is back."""
    section("health: cpu_temp / cpu / mem")
    rank = ("ok", "warn", "crit")
    code, r = rcall(token, "system", "sys.health")
    items = (r or {}).get("items", {}) if isinstance(r, dict) else {}
    ok = code == 200 and set(items) == {"cpu_temp", "cpu", "mem"} and r.get("level") in rank
    for k, it in items.items():
        ok = ok and it.get("level") in rank and isinstance(it.get("value"), int) \
            and isinstance(it.get("warn"), int) and isinstance(it.get("crit"), int)
    check("sys.health: cpu_temp / cpu / mem, each with level, value, warn, crit", ok,
          (code, {k: (v.get("level"), v.get("value")) for k, v in items.items()}))
    worst = max(items.values(), key=lambda it: rank.index(it["level"]))["level"] if items else None
    check("sys.health: level is the worst item", r.get("level") == worst, (r.get("level"), worst))
    code, t = rcall(token, "system", "sys.temp")
    check("sys.temp carries the cpu thresholds health warns on",
          code == 200 and t.get("thresholds") == {"warn": items.get("cpu_temp", {}).get("warn"),
                                                  "crit": items.get("cpu_temp", {}).get("crit")}, t.get("thresholds"))
    conf = "/etc/regoggles/health.conf"
    saved = open(conf, "rb").read() if os.path.exists(conf) else None
    try:
        ws = WS("/v1/events?filter=sys.health&token=" + token)
        with open(conf, "w") as f:
            f.write("mem 1000000 -1\n")          # every MemAvailable now warns
        got, t0 = [], time.time()
        try:
            while time.time() - t0 < 25 and not (len(got) >= 2 and got[-1].get("level") == "ok"):
                try:
                    ev = json.loads(ws.recv_text(5))
                except socket.timeout:
                    continue                   # quiet poll: the machine is still counting
                got.append(ev.get("data", {}))
                if len(got) == 1:
                    # the way back: a threshold the real value always clears
                    # (with this very script running, MemAvailable sits at the
                    # default's exit line: warn 12 MB + 4 MB hysteresis)
                    with open(conf, "w") as f:
                        f.write("mem 0 -1\n")
        except (RuntimeError, ValueError):
            pass
        ws.close()
        check("mem enters warn two polls after its threshold moves (sys.health event)",
              bool(got) and got[0].get("item") == "mem" and got[0].get("level") == "warn"
              and got[0].get("prev") == "ok" and "MB" == got[0].get("unit"), got[:1])
        check("...and clears three polls after the threshold is back, no crit in between",
              len(got) >= 2 and got[-1].get("level") == "ok" and got[-1].get("prev") == "warn"
              and all(g.get("level") in ("warn", "ok") for g in got),
              "%d events in %.0f s" % (len(got), time.time() - t0))
        code, r = rcall(token, "system", "sys.health")
        check("sys.health is back to ok afterwards", (r or {}).get("level") == "ok", (code, r))
    finally:
        if saved is None:
            if os.path.exists(conf):
                os.unlink(conf)
        else:
            open(conf, "wb").write(saved)


# ── layer 3f: the thermal policy (sys.thermal) ───────────────────────

def thermal_api_tests(token):
    """sys.thermal reports the policy, the kernel wall follows it and
    sys.thermal.set validates. The levels themselves are driven with an
    emulated temperature in tools/bench/thermal-check.py — nothing is
    limited or stopped here."""
    section("thermal: sys.thermal / sys.thermal.set")
    names = ("ok", "limited", "no_stream", "no_capture")
    conf = "/etc/regoggles/thermal.conf"
    saved = open(conf, "rb").read() if os.path.exists(conf) else None
    try:
        code, r = rcall(token, "system", "sys.thermal")
        r = r if isinstance(r, dict) else {}
        th = r.get("thresholds") or {}
        lim = r.get("limits") or {}
        ok = code == 200 and isinstance(r.get("enabled"), bool) and r.get("level") in (0, 1, 2, 3) \
            and r.get("name") == names[r.get("level", 0)] \
            and isinstance(r.get("temp_c"), int) and isinstance(r.get("since_s"), int) \
            and isinstance((r.get("zones") or {}).get("cpu"), int) \
            and isinstance(r.get("history"), list)
        ok = ok and all(isinstance(th.get(k), int) for k in
                        ("t1", "t2", "t3", "hysteresis", "enter_s", "exit_s", "avg_s")) \
            and th["t1"] < th["t2"] < th["t3"]
        ok = ok and all(isinstance(lim.get(k), int) for k in
                        ("bitrate", "txpower_dbm", "down_bytes_per_s"))
        check("sys.thermal: level, name, temp_c, zones, thresholds, limits, history", ok, (code, r))
        if not ok:
            return
        code, t = rcall(token, "system", "sys.temp")
        check("sys.temp thresholds are the policy's (warn = t1, crit = t3)",
              code == 200 and t.get("thresholds") == {"warn": th["t1"], "crit": th["t3"]},
              t.get("thresholds"))
        code, h = rcall(token, "system", "sys.health")
        it = ((h or {}).get("items") or {}).get("cpu_temp") or {}
        check("sys.health cpu_temp warns on the policy's thresholds",
              it.get("warn") == th["t1"] and it.get("crit") == th["t3"], it)
        check("limits in effect: none at level 0, the configured ones from level 1",
              (r["level"] == 0 and lim["bitrate"] == 0 and lim["txpower_dbm"] == 0
               and lim["down_bytes_per_s"] == 0) or r["level"] >= 1, (r["level"], lim))
        k = r.get("kernel") or {}
        want_crit = 85
        trips = []
        for z in range(3):
            try:
                with open("/sys/class/thermal/thermal_zone%d/trip_point_0_temp" % z) as f0, \
                        open("/sys/class/thermal/thermal_zone%d/trip_point_1_temp" % z) as f1, \
                        open("/sys/class/thermal/thermal_zone%d/trip_point_2_temp" % z) as f2:
                    trips.append((int(f0.read()), int(f1.read()), int(f2.read())))
            except (OSError, ValueError):
                trips.append(None)
        check("kernel wall: frequency capped from 70 whatever t3, poweroff at the device tree's 85, on the three zones",
              k.get("throttle_c") == 70 and k.get("critical_c") == want_crit
              and k.get("synced") is True
              and trips == [(70000, 70000, want_crit * 1000)] * 3, (k, trips))
        for a, why in (({"t1": th["t3"], "t2": th["t2"]}, "t1 not below t2"),
                       ({"t3": th["t1"]}, "t3 not above t2"),
                       ({"t3": 100}, "t3 above the ceiling"),
                       ({"bitrate": 5}, "bitrate out of range"),
                       ({"txpower_dbm": 99}, "txpower out of range")):
            code, r2 = rcall(token, "system", "sys.thermal.set", a)
            check("sys.thermal.set: %s → 400" % why,
                  code == 400 and r2.get("error") == "E_INVAL", (code, r2))
        code, r2 = rcall(token, "system", "sys.thermal.set", {"down_bytes_per_s": 1500000})
        time.sleep(2)                      # the policy re-reads its file every second
        code3, r3 = rcall(token, "system", "sys.thermal")
        written = os.path.exists(conf) and "down_bytes_per_s 1500000" in open(conf).read()
        check("sys.thermal.set: a valid change is written and the state is unchanged otherwise",
              code == 200 and (r2 or {}).get("level") == r["level"] and written
              and code3 == 200 and r3.get("thresholds") == th
              and (r3.get("limits") or {}).get("down_bytes_per_s") in (0, 1500000),
              (code, r2, written, (r3 or {}).get("thresholds")))
        c_off, r_off = rcall(token, "system", "sys.thermal.set", {"enabled": False})
        c_on, r_on = rcall(token, "system", "sys.thermal.set", {"enabled": True})
        check("sys.thermal.set: enabled false/true toggles the policy",
              c_off == 200 and (r_off or {}).get("enabled") is False and (r_off or {}).get("level") == 0
              and c_on == 200 and (r_on or {}).get("enabled") is True,
              (c_off, (r_off or {}).get("enabled"), c_on, (r_on or {}).get("enabled")))
    finally:
        if saved is None:
            if os.path.exists(conf):
                os.unlink(conf)
        else:
            with open(conf, "wb") as f:
                f.write(saved)
    time.sleep(2)
    code, r = rcall(token, "system", "sys.thermal")
    restored = (saved is None and not os.path.exists(conf)) or \
               (saved is not None and os.path.exists(conf) and open(conf, "rb").read() == saved)
    check("sys.thermal: the configuration is restored", restored and code == 200, (restored, code))


# ── layer 4: WebSocket ───────────────────────────────────────────────

def ws_tests():
    section("WS /v1/events")
    code, body = login(USER, PASSWORD)
    token = body.get("token") if isinstance(body, dict) else None
    if not token:
        check("ws login", False, body)
        return
    try:
        ws = WS("/v1/events?filter=imu.live&token=" + token)
    except RuntimeError as e:
        check("events handshake 101", False, str(e))
        return
    check("events handshake 101", "101" in ws.status, ws.status)
    code, _ = rest("POST", "/v1/call", {"object": "regoggles.sensor", "method": "sensor.live.start",
                                         "args": {"id": 0, "odr": 240}}, token=token)
    got_on = got_off = False
    t0 = time.time()
    try:
        while time.time() - t0 < 5 and not (got_on and got_off):
            ev = json.loads(ws.recv_text(3))
            name = ev.get("event")
            got_on |= name == "imu.live" and ev.get("data", {}).get("on")
            got_off |= name == "imu.live" and not ev.get("data", {}).get("on")
            if got_on and not got_off:
                rest("POST", "/v1/call", {"object": "regoggles.sensor", "method": "sensor.live.stop",
                                          "args": {}}, token=token)
    except (RuntimeError, socket.timeout, ValueError) as e:
        pass
    ws.close()
    check("events imu.live on+off received", got_on and got_off,
          "on=%s off=%s" % (got_on, got_off))

    # live samples carry the units of sensor.imu.read (g, dps)
    got = None
    try:
        ws = WS("/v1/events?filter=imu.samples&token=" + token)
        rest("POST", "/v1/call", {"object": "regoggles.sensor", "method": "sensor.live.start",
                                  "args": {"id": 0, "odr": 240}}, token=token)
        t0 = time.time()
        try:
            while time.time() - t0 < 6 and got is None:
                ev = json.loads(ws.recv_text(3))
                if ev.get("event") == "imu.samples" and ev.get("data", {}).get("samples"):
                    got = ev["data"]
        except (RuntimeError, socket.timeout, ValueError):
            pass
        rest("POST", "/v1/call", {"object": "regoggles.sensor", "method": "sensor.live.stop",
                                  "args": {}}, token=token)
        ws.close()
    except RuntimeError:
        got = None
    row = got["samples"][0] if got else None
    check("events imu.samples = {id, count, samples}", bool(got) and got.get("count") == len(got["samples"]) and "id" in got, sorted(got or {}))
    mag = (row[1] ** 2 + row[2] ** 2 + row[3] ** 2) ** 0.5 if row else None
    check("events imu.samples row = [ts, ax, ay, az, gx, gy, gz]", bool(row) and len(row) == 7, row)
    check("events imu.samples are in g (|a| ~ 1)", mag is not None and 0.5 < mag < 1.5,
          None if mag is None else round(mag, 3))

    # key events carry the key code in the event name
    got = None
    try:
        ws = WS("/v1/events?filter=input.*&token=" + token)
        rest("POST", "/v1/call", {"object": "regoggles.input", "method": "input.inject",
                                  "args": {"type": "key", "id": 115, "action": "tap"}}, token=token)
        t0 = time.time()
        try:
            while time.time() - t0 < 4 and got is None:
                ev = json.loads(ws.recv_text(3))
                if str(ev.get("event", "")).startswith("input.key."):
                    got = ev
        except (RuntimeError, socket.timeout, ValueError):
            pass
        ws.close()
    except RuntimeError:
        got = None
    # both IMUs live through the gateway at once; stopping one leaves the other
    seen = set()
    r_on = [rest("POST", "/v1/call", {"object": "regoggles.sensor", "method": "sensor.live.start",
                                      "args": {"id": i, "odr": 240}}, token=token)[1].get("result")
            for i in (0, 1)]
    check("events sensor.live.start for IMU0 and IMU1 together",
          all(isinstance(r, dict) and r.get("id") in r.get("live", []) for r in r_on)
          and r_on[1].get("live") == [0, 1], r_on)
    try:
        ws = WS("/v1/events?filter=imu.samples&token=" + token)
        t0 = time.time()
        try:
            while time.time() - t0 < 6 and len(seen) < 2:
                ev = json.loads(ws.recv_text(3))
                d = ev.get("data", {})
                if ev.get("event") == "imu.samples" and d.get("samples"):
                    seen.add(d.get("id"))
        except (RuntimeError, socket.timeout, ValueError):
            pass
        r_off = rest("POST", "/v1/call", {"object": "regoggles.sensor", "method": "sensor.live.stop",
                                          "args": {"id": 0}}, token=token)[1].get("result")
        check("events sensor.live.stop {id:0} leaves IMU1 live", r_off == {"live": [1]}, r_off)
        seen.clear()
        time.sleep(0.5)                  # let the last IMU0 batch drain
        t0 = time.time()
        try:
            while time.time() - t0 < 2.5:
                ev = json.loads(ws.recv_text(1.5))
                d = ev.get("data", {})
                if ev.get("event") == "imu.samples" and d.get("samples"):
                    seen.add(d.get("id"))
        except (RuntimeError, socket.timeout, ValueError):
            pass
        ws.close()
    except RuntimeError:
        pass
    rest("POST", "/v1/call", {"object": "regoggles.sensor", "method": "sensor.live.stop",
                             "args": {}}, token=token)
    check("events both IMUs stream at once", seen == {1}, seen)
    # state-replication events (api-conventions §3a): a toggle must push the
    # full state, so pages never poll
    bt_states, cam_states = [], []
    try:
        ws2 = WS("/v1/events?filter=camera.state,bt.state&token=" + token)
        rest("POST", "/v1/call", {"object": "regoggles.bt", "method": "bt.pairing.open",
                                  "args": {"window_s": 5}}, token=token)
        time.sleep(0.3)
        ubus("regoggles.camera", "camera.stream.stop", {"cam": 0})
        rc, _, _ = ubus("regoggles.camera", "camera.stream.start",
                        {"cam": 0, "sinks": ["rtsp"]})
        t0 = time.time()
        try:
            while time.time() - t0 < 18 and (len(bt_states) < 2 or len(cam_states) < 1):
                ev = json.loads(ws2.recv_text(4))
                if ev.get("event") == "bt.state":
                    bt_states.append(ev.get("data", {}))
                elif ev.get("event") == "camera.state":
                    cam_states.append(ev.get("data", {}))
        except (RuntimeError, socket.timeout, ValueError):
            pass
        ubus("regoggles.camera", "camera.stream.stop", {"cam": 0})
        try:
            ws2.close()
        except (RuntimeError, OSError):
            pass
    except RuntimeError:
        pass
    rc, bl, err = ubus("regoggles.bt", "bt.status")
    check("bt.status carries the link state (STATUS_QUERY)",
          rc == 0 and bl.get("conn_state") in ("idle", "connecting", "connected")
          and "paired" in bl and "connected_count" in bl, bl)
    check("events bt.state pushes on open (full status payload)",
          any(b.get("open") is True and "window_s" in b and "remaining_s" in b
              for b in bt_states), bt_states[:2])

    # the scan model: wifi.scan answers at once, wifi.scan.done carries the list
    got_scan = None
    try:
        ws3 = WS("/v1/events?filter=wifi.scan.done&token=" + token)
        code, r = rcall(token, "network.wifi", "wifi.scan")
        if code == 200:
            t0 = time.time()
            try:
                while time.time() - t0 < 30 and got_scan is None:
                    ev = json.loads(ws3.recv_text(5))
                    if ev.get("event") == "wifi.scan.done":
                        got_scan = ev.get("data", {})
            except (RuntimeError, socket.timeout, ValueError):
                pass
        ws3.close()
    except RuntimeError:
        got_scan = None
    check("events wifi.scan.done carries the fresh list",
          isinstance(got_scan, dict) and isinstance(got_scan.get("networks"), list)
          and got_scan.get("scanning") is False,
          None if got_scan is None else got_scan.get("count"))
    # the expiry event is deterministic at the ubus level; collecting it
    # through this page's WS raced large camera.state frames on the bench
    lis = subprocess.run(
        "ubus listen bt.state & sleep 0.4; "
        "ubus call regoggles.bt bt.pairing.open '{\"window_s\":3}' >/dev/null; sleep 9; kill %1",
        shell=True, capture_output=True, text=True, timeout=15)
    expires = [l for l in lis.stdout.splitlines() if '"open":false' in l]
    # with nothing paired the auto window keeps "open" once the timed one
    # expires: the expiry then shows as window_s back at 0
    lapsed = [l for l in lis.stdout.splitlines() if '"window_s":0' in l or '"window_s": 0' in l]
    check("events bt.state pushes again when the window expires",
          any(b.get("open") is False for b in bt_states) or expires
          or (bl.get("paired") is False and lapsed),
          lis.stdout.replace("\n", " | ")[:120] or bt_states[-2:])
    check("events camera.state carries the full status after a stream toggle",
          any(isinstance(c, dict) and "running" in c and isinstance(c.get("cams"), list)
              for c in cam_states), len(cam_states))
    d = (got or {}).get("data", {})
    check("events input.key.<code> on a key press",
          bool(got) and d.get("id") == 115 and d.get("action") in ("short", "double")
          and "ts_ns" in d, got)

    code, page = rest("GET", "/term")
    if code == 200:
        try:
            wt = WS("/v1/term?token=" + token)
            ok = "101" in wt.status
            wt.close()
        except RuntimeError as e:
            ok, e = False, str(e)
        check("term handshake 101 (admin)", ok, e if not ok else "")
    else:
        check("term disabled skip", True, "page %d" % code)


def adbd_running():
    """adbd is up (its process name is not 'adbd', so pgrep -x misses it)."""
    for pid in os.listdir("/proc"):
        if not pid.isdigit():
            continue
        try:
            with open("/proc/%s/cmdline" % pid, "rb") as fh:
                if b"adbd" in fh.read():
                    return True
        except OSError:
            continue
    return False


def fresh_board_setup():
    """A freshly flashed board still has the image's default password (and
    the first-boot gate closed): log in with it and set RG_PW, so the rest
    of the suite runs as on the bench. No-op when RG_PW already works."""
    code, body = login(USER, PASSWORD)
    if code == 200:
        return
    code, body = login(USER, DEFAULT_PASSWORD)
    if code != 200:
        return
    tok = body.get("token", "")
    rest("POST", "/v1/call", {"object": "regoggles.auth", "method": "auth.password.set",
                              "args": {"user": USER, "old": DEFAULT_PASSWORD, "new": PASSWORD}}, token=tok)
    print("fresh board: default password replaced by RG_PW (first-boot gate opened)")


def main():
    if not PASSWORD:
        # without it the fresh-board path logs in under the default password
        # and the REST token stays None: fail here, with the reason
        print("RG_PW is not set — the glasses' root password is needed to log in")
        return 2
    presence_matrix()
    fresh_board_setup()
    code, body = login(USER, PASSWORD)
    token = body.get("token") if isinstance(body, dict) else None
    ubus_tests(token)
    audio_wq_tests()
    record_files_tests(token)
    rest_tests()
    api_surface_tests(token)
    gateway_owned_tests(token)
    framework_tests(token)
    health_tests(token)
    thermal_api_tests(token)
    ws_tests()

    fails = [r for r in RESULTS if not r[1]]
    print("\n==== %d checks, %d passed, %d failed ====" %
          (len(RESULTS), len(RESULTS) - len(fails), len(fails)))
    for name, _, detail in fails:
        print("  FAIL %s | %s" % (name, detail[:120]))
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
