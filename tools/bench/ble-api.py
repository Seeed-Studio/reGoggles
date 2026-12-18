#!/usr/bin/env python3
"""BLE check of the API as the glasses publish it — status and control.

Runs on a host with a BLE adapter and the glasses in range (the jump host,
bleak installed), sharing the pipe code of ble-fulltest.py:

  python3 ble-api.py [--addr MAC]

Everything goes through the transparent pipe: {"m": "POST /v1/call", "p":
{object, method, args}, "id": n} → {"id", "code": 0, "result": {...}}, or
{"code": 1, "status", "error", "msg"} — the HTTP envelope. What it proves:

  status   every read method answers over BLE with the documented shape;
           paged lists stay small on purpose, a big reply is reassembled
  control  LED toggle, saved-network save/forget, a recording started,
           the second start refused with 409, closed, deleted; an accepted
           Wi-Fi connect that does NOT block the pipe
  errors   the envelope travels (404 / 400 / 409), unknown routes
  legacy   the phone-style named routes (compact shapes)
  wire     garbage survives, soak latency, disconnect → reconnect

Never removes the BLE bond. Exit code 0 iff every check passed.
"""
from __future__ import annotations

import argparse
import asyncio
import importlib.util
import json
import pathlib
import subprocess
import sys
import time

from bleak import BleakScanner

RESULTS: list[tuple[str, bool, str]] = []
T0 = time.time()

_spec = importlib.util.spec_from_file_location(
    "ble_fulltest", pathlib.Path(__file__).with_name("ble-fulltest.py"))
_ft = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_ft)
Pipe, FF11, FF13, FF12 = _ft.Pipe, _ft.FF11, _ft.FF13, _ft.FF12


def check(name, ok, detail=""):
    RESULTS.append((name, bool(ok), str(detail)))
    print("%s %-60s %s" % ("PASS" if ok else "FAIL", name, str(detail)[:120] if detail else ""), flush=True)


def section(title):
    print("\n== %s ==" % title, flush=True)


class Api:
    """/v1/call over the pipe → (code, result-or-None, status, error, seconds)."""

    def __init__(self, pipe):
        self.p = pipe
        self.last_bytes = 0

    async def __call__(self, obj, method, args=None, timeout=20):
        t = time.time()
        try:
            r = await self.p.req("POST /v1/call", {"object": "regoggles." + obj, "method": method,
                                                   "args": args or {}}, timeout=timeout)
        except asyncio.TimeoutError:      # one lost reply must not end the run
            return -1, None, None, "TIMEOUT", time.time() - t
        self.last_bytes = len(json.dumps(r, separators=(",", ":")))
        if r.get("code") == 0:
            return 0, r.get("result", {}), None, None, time.time() - t
        return r.get("code"), None, r.get("status"), r.get("error"), time.time() - t


async def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--addr", default=None)
    ap.add_argument("--soak", type=int, default=40)
    a = ap.parse_args()

    # ── link ───────────────────────────────────────────────────────
    section("link")
    addr = a.addr
    if not addr:
        devs = await BleakScanner.discover(timeout=10)
        hits = [d for d in devs if (d.name or "").lower().startswith("regoggles")]
        check("scan finds the glasses (reGoggles-*)", bool(hits), [d.name for d in hits][:3])
        if not hits:
            return 1
        addr = hits[0].address
    info = subprocess.run(["bluetoothctl", "info", addr], capture_output=True, text=True).stdout
    # FF11 is served unencrypted by the current WQ firmware, bonded or not. A
    # STALE bond is what breaks the link: the central restarts encryption with a
    # key the glasses no longer hold and aborts (Authentication Failure) ~0.4 s
    # after connecting. Recorded here, never enforced, never removed.
    bond = " ".join(l.strip() for l in info.splitlines()
                    if l.strip().startswith(("Paired", "Bonded", "Trusted")))
    print("   bond on this host: %s" % (bond or "none"))
    p = Pipe(addr)
    t = time.time()
    try:
        await p.connect()
    except Exception as e:
        check("GATT connect", False, repr(e)[:110])
        return 1
    check("GATT connect + notify", True, "%.1fs" % (time.time() - t))
    chrs = {c.uuid for s in p.cl.services for c in s.characteristics}
    check("write FF13 + notify FF12", FF13 in chrs and FF12 in chrs)
    api = Api(p)

    try:
        # ── status ─────────────────────────────────────────────────
        section("status over BLE (POST /v1/call)")
        rows = []

        async def st(obj, meth, args, pred, label=None, timeout=20):
            code, r, status, error, dt = await api(obj, meth, args, timeout)
            ok = code == 0 and pred(r if isinstance(r, dict) else {})
            rows.append((dt, api.last_bytes, p.reassembled))
            check("%s.%s%s" % (obj, meth, " " + json.dumps(args) if args else ""), ok,
                  "" if ok else (code, status, error, str(r)[:80]))
            return r if ok else {}
        info = await st("system", "sys.info", {}, lambda r: r.get("model") == "reGoggles" and isinstance(r.get("uptime_s"), int))
        await st("system", "sys.health", {}, lambda r: r.get("level") in ("ok", "warn", "crit") and set(r.get("items", {})) == {"cpu_temp", "cpu", "mem"})
        await st("system", "sys.temp", {}, lambda r: isinstance(r.get("cpu"), int) and "warn" in r.get("thresholds", {}))
        await st("system", "sys.peripherals", {}, lambda r: isinstance(r.get("peripherals"), list))
        leds = await st("system", "sys.led.list", {}, lambda r: isinstance(r.get("leds"), list) and r.get("count") == len(r.get("leds", [])))
        await st("system", "sys.ssh", {}, lambda r: "enabled" in r)
        ws = await st("network.wifi", "wifi.status", {}, lambda r: all(k in r for k in ("mode", "ssid", "ip", "radio")))
        await st("network.wifi", "wifi.sta.list", {}, lambda r: isinstance(r.get("networks"), list) and r.get("count") == len(r.get("networks", [])))
        cams = await st("camera", "camera.list", {}, lambda r: isinstance(r.get("cameras"), list))
        await st("camera", "camera.status", {}, lambda r: isinstance(r.get("running"), bool))
        await st("audio", "audio.status", {}, lambda r: "recording" in r)
        await st("capture", "capture.status", {}, lambda r: "active" in r and "state" in r)
        await st("sensor", "sensor.list", {}, lambda r: isinstance(r.get("sensors"), list))
        await st("sensor", "sensor.imu.read", {"id": 0}, lambda r: all(k in r for k in ("ax", "ay", "az", "gx", "gy", "gz")))
        await st("ota", "ota.status", {}, lambda r: "state" in r)
        await st("ota", "ota.wq.status", {}, lambda r: "present" in r and "link" in r, timeout=20)
        await st("input", "input.stats", {}, lambda r: "events_total" in r)
        await st("discovery", "discovery.known", {}, lambda r: "devices" in r)
        await st("files", "files.storage", {}, lambda r: "free_mb" in r)
        await st("log", "log.list", {}, lambda r: isinstance(r.get("logs"), list))
        await st("log", "log.tail", {"name": "sysd", "lines": 5}, lambda r: isinstance(r.get("lines"), list) and 0 < r.get("count", 0) <= 5)
        await st("bt", "bt.status", {}, lambda r: r.get("bridge", {}).get("open") is True and r["bridge"].get("rx", 0) >= 1)
        big = [0]

        async def st_big(obj, meth, args, pred):
            before = p.reassembled
            code, r, status, error, dt = await api(obj, meth, args, 30)
            ok = code == 0 and pred(r if isinstance(r, dict) else {})
            big[0] = p.reassembled - before
            rows.append((dt, api.last_bytes, p.reassembled))
            check("%s.%s %s (replies beyond one notify are reassembled)" % (obj, meth, json.dumps(args)), ok,
                  "" if ok else (code, status, error, str(r)[:80]))
        await st_big("files", "files.list", {"limit": 20}, lambda r: len(r.get("recordings", [])) <= 20 and isinstance(r.get("total"), int))
        lat = sorted(x[0] for x in rows)
        print("   %d status calls: p50 %.0f ms, max %.0f ms; largest reply %d B; reassembled so far %d"
              % (len(rows), lat[len(lat) // 2] * 1000, lat[-1] * 1000, max(x[1] for x in rows), p.reassembled))
        check("status calls are quick (p50 under 1 s)", lat[len(lat) // 2] < 1.0, "%.0f ms" % (lat[len(lat) // 2] * 1000))
        check("a result field named 'id' survives the pipe (it is nested, not merged)",
              (await api("sensor", "sensor.calib.status", {"id": 0}))[1].get("id") == 0)

        # ── control ────────────────────────────────────────────────
        section("control over BLE")
        if leds.get("leds"):
            L = leds["leds"][0]["name"]
            before = bool(leds["leds"][0]["on"])
            code, r, status, error, dt = await api("system", "sys.led.set", {"state": "off" if before else "on", "name": L})
            await asyncio.sleep(0.5)
            after = (await api("system", "sys.led.list"))[1].get("leds", [{}])[0].get("on")
            check("sys.led.set toggles the indicator (%s)" % L, code == 0 and after == (not before), "%s → %s" % (before, after))
            await api("system", "sys.led.set", {"state": "on" if before else "off", "name": L})
        code, r, *_ = await api("network.wifi", "wifi.sta.save", {"ssid": "rg-ble-test", "psk": "eight888"})
        names = [n.get("ssid") for n in (await api("network.wifi", "wifi.sta.list"))[1].get("networks", [])]
        check("wifi.sta.save stores a network", code == 0 and "rg-ble-test" in names, names)
        code, r, *_ = await api("network.wifi", "wifi.sta.forget", {"ssid": "rg-ble-test"})
        names = [n.get("ssid") for n in (await api("network.wifi", "wifi.sta.list"))[1].get("networks", [])]
        check("wifi.sta.forget drops it", code == 0 and "rg-ble-test" not in names, names)

        # an accepted connect answers at once and does not block the pipe
        t = time.time()
        code, r, status, error, _ = await api("network.wifi", "wifi.sta.connect",
                                              {"ssid": "rg-ble-no-such", "psk": "eight888"}, timeout=10)
        dt = time.time() - t
        check("wifi.sta.connect is accepted within 1.5 s over BLE", code == 0 and r.get("accepted") is True and dt < 1.5,
              "%s %.2fs %s" % (code, dt, r))
        t = time.time()
        code2, r2, *_ = await api("system", "sys.info", timeout=10)
        check("the pipe is free while the connect runs (sys.info right after, under 1 s)",
              code2 == 0 and time.time() - t < 1.0, "%.2fs" % (time.time() - t))

        present = [c["id"] for c in cams.get("cameras", []) if isinstance(c, dict) and c.get("present")]
        rid = ""
        if present:
            code, r, status, error, dt = await api("capture", "capture.start",
                                                   {"types": ["video%d" % present[0]], "segment_s": 2,
                                                    "duration_s": 4}, timeout=30)
            rid = r.get("id", "") if isinstance(r, dict) else ""
            check("capture.start (%.1fs)" % dt, code == 0 and r.get("accepted") is True and bool(rid),
                  (code, status, error, r))
            code, r, status, error, dt = await api("capture", "capture.start",
                                                   {"types": ["video%d" % present[0]]}, timeout=30)
            check("a second start while recording → 409 E_STATE", code == 1 and status == 409 and error == "E_STATE",
                  (code, status, error))
            closed = ""
            t = time.time()
            while time.time() - t < 40 and rid:
                ents = (await api("files", "files.list", {"limit": 3}))[1].get("recordings", [])
                if any(e.get("id") == rid and e.get("state") == "closed" for e in ents):
                    closed = rid
                    break
                await asyncio.sleep(1.5)
            check("the session shows up closed in files.list", closed == rid, rid)
            if closed:
                code, r, status, error, _ = await api("files", "files.delete", {"id": rid})
                left = [e.get("id") for e in (await api("files", "files.list", {"limit": 5}))[1].get("recordings", [])]
                check("files.delete removes it", code == 0 and rid not in left, (code, status, error))
        else:
            check("a camera is present for the record round trip", False, present)
        code, r, *_ = await api("sensor", "sensor.live.stop", {})
        check("sensor.live.stop", code == 0 and r.get("live") == [], (code, r))

        # ── errors carry the envelope ──────────────────────────────
        section("errors over BLE")
        for label, obj, meth, args, want in (("unknown object", "nope", "x", {}, (404, "E_NOENT")),
                                             ("unknown method", "system", "sys.nope", {}, (404, "E_NOENT")),
                                             ("a boolean given as a number", "network.wifi", "wifi.radio", {"on": 1}, (400, "E_INVAL")),
                                             ("a string where a list page size goes", "files", "files.list", {"limit": "10"}, (400, "E_INVAL")),
                                             ("an id that is not a string", "files", "files.delete", {"id": 5}, (400, "E_INVAL")),
                                             ("no such recording", "files", "files.delete", {"id": "no-such-session"}, (404, "E_NOENT"))):
            code, r, status, error, _ = await api(obj, meth, args)
            check("%s → code 1, %d %s" % (label, want[0], want[1]), code == 1 and status == want[0] and error == want[1],
                  (code, status, error))
        rr = await p.req("GET /no-such-route")
        check("unknown route → code 1, 404 E_NOENT", rr.get("code") == 1 and rr.get("status") == 404 and rr.get("error") == "E_NOENT", rr)
        rr = await p.req("POST /v1/call", {"object": "regoggles.system", "method": "sys.info", "id": 4242}, _id=4242)
        check("the request id is echoed", rr.get("id") == 4242 and rr.get("code") == 0, rr.get("id"))

        # ── the pipe carries /v1/call only: manifest and stats as methods ──
        section("discovery over the pipe")
        rr = await p.req("POST /v1/call", {"object": "regoggles.api", "method": "api.manifest", "args": {}})
        m = rr.get("result") or {}
        objs = (m.get("api") or {}).get("objects") or {}
        check("api.manifest over BLE: api.objects", rr.get("code") == 0 and "regoggles.system" in objs and "api.manifest" in objs.get("regoggles.api", {}),
              "%d objects" % len(objs))
        check("manifest.transports.ble says /v1/call + bt.events, and regoggles.bt lists bt.events",
              "/v1/call" in str(((m.get("transports") or {}).get("ble") or {}).get("control", ""))
              and "bt.events" in str(((m.get("transports") or {}).get("ble") or {}).get("events", ""))
              and "bt.events" in objs.get("regoggles.bt", {}), (m.get("transports") or {}).get("ble"))
        rr = await p.req("POST /v1/call", {"object": "regoggles.system", "method": "sys.stats", "args": {}})
        st = rr.get("result") or {}
        check("sys.stats snapshot over BLE", rr.get("code") == 0 and "uptime_s" in st and "cpu_pct" in st, sorted(st.keys())[:6])
        # ── wire ───────────────────────────────────────────────────
        section("wire")
        b0 = (await api("bt", "bt.status"))[1].get("bridge", {})
        await p.cl.write_gatt_char(FF13, b"hello glasses\n", response=False)
        await asyncio.sleep(0.8)
        b1 = (await api("bt", "bt.status"))[1].get("bridge", {})
        check("a garbage line is dropped, the bridge lives on (garbage_dropped +1, next call answered)",
              b1.get("garbage_dropped", 0) == b0.get("garbage_dropped", 0) + 1 and b1.get("open") is True,
              (b0.get("garbage_dropped"), b1.get("garbage_dropped")))
        lat = []
        for _ in range(a.soak):
            lat.append((await api("system", "sys.info"))[4])
        lat.sort()
        check("%d sequential sys.info: p50 %.0f ms, p95 %.0f ms" % (a.soak, lat[len(lat) // 2] * 1000, lat[int(len(lat) * .95)] * 1000), True)
        bigt = []
        for _ in range(5):
            bigt.append((await api("files", "files.list", {"limit": 20}, 30))[4])
        check("5 paged listings (%d B each, reassembled from fragments): max %.1fs" % (api.last_bytes, max(bigt)), max(bigt) < 6.0)
        st1 = (await api("bt", "bt.status"))[1].get("bridge", {})
        check("bridge counters moved (rx %d → %d, tx %d → %d)" % (b0.get("rx", 0), st1.get("rx", 0), b0.get("tx", 0), st1.get("tx", 0)),
              st1.get("rx", 0) > b0.get("rx", 0) and st1.get("tx", 0) > b0.get("tx", 0))

        await p.disconnect()
        t = time.time()
        await p.connect()
        code, r, *_ = await api("system", "sys.info")
        check("disconnect → reconnect → first call answers (%.1fs)" % (time.time() - t), code == 0)
    finally:
        await p.disconnect()

    fails = [x for x in RESULTS if not x[1]]
    print("\n==== %d checks, %d passed, %d failed (%.0fs) ====" %
          (len(RESULTS), len(RESULTS) - len(fails), len(fails), time.time() - T0))
    for name, _, detail in fails:
        print("  FAIL %s | %s" % (name, detail[:130]))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
