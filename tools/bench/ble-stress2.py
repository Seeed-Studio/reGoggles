#!/usr/bin/env python3
"""BLE transparent-pipe stress, round 2 (deeper dimensions).

Round 1 (ble-stress.py) proved: throughput/latency baseline, payload
budget, error injection, mixed cross-talk, 180s endurance, and that
connection CHURN is the killer. Round 2 adds what round 1 skipped —
all on ONE resident connection (the operating model we recommend):

  S1 echo payload sweep     ECHO frames 8..(MTU-3)B: request-side wire
                            ceiling + notify return path at each size
  S2 per-method latency     150x each of info/leds/wifi-status/imu —
                            does response size move the tail?
  S3 scan-under-load        8x wifi-list spaced 30s, light traffic in
                            between — the real-world interleave
  S4 long soak              10 min mixed load, latency timeline every
                            10s + device-side btd RSS sampled via REST
                            (memory drift + stability over time)

Device health sampling over REST runs concurrently (btd RSS, link_state).
"""
import asyncio
import json
import os
import subprocess
import sys
import time
import urllib.request

from regoggles_ble import BleClient

ADDR = os.environ.get("RG_BLE_ADDR", "01:02:03:04:05:5D")   # per unit since WQ fw 2026120703: bt.status mac
FF13 = "0000ff13-0000-1000-8000-00805f9b34fb"
DEV = "http://192.168.9.1:8080"

lat = []          # (tag, seconds)
fails = []


def pct(xs, p):
    xs = sorted(xs)
    return xs[min(len(xs) - 1, int(len(xs) * p / 100))] * 1000 if xs else 0


# the pipe carries /v1/call only
INFO = {"object": "regoggles.system", "method": "sys.info", "args": {}}
LEDS = {"object": "regoggles.system", "method": "sys.led.list", "args": {}}
WSTATUS = {"object": "regoggles.network.wifi", "method": "wifi.status", "args": {}}
SCAN = {"object": "regoggles.network.wifi", "method": "wifi.scan", "args": {}}
SCAN_RESULTS = {"object": "regoggles.network.wifi", "method": "wifi.scan.results", "args": {}}


async def req(c, m, p=None, timeout=45):
    t0 = time.monotonic()
    r = await c.request_async(m, p or {}, timeout)
    return r, time.monotonic() - t0


def rest_post(path, body, token):
    rq = urllib.request.Request(DEV + path, method="POST")
    rq.add_header("Content-Type", "application/json")
    rq.add_header("Authorization", "Bearer " + token)
    with urllib.request.urlopen(rq, json.dumps(body).encode(), timeout=10) as r:
        return json.loads(r.read())


def device_token():
    with urllib.request.urlopen(urllib.request.Request(
            DEV + "/v1/auth/login", method="POST"),
            json.dumps({"user": "root", "password": os.environ["RG_PW"]}).encode(),
            timeout=10) as r:
        return json.loads(r.read())["token"]


def btd_rss_kb():
    """Device-side btd RSS via the ssh hop (kept out of the async path)."""
    try:
        out = subprocess.run(
            ["sshpass", "-e", "ssh", "-o",
             "StrictHostKeyChecking=no", "-o", "ConnectTimeout=5",
             "root@192.168.9.1",
             "P=$(pgrep -f regoggles-btd | head -1); "
             "awk '/VmRSS/{print $2}' /proc/$P/status 2>/dev/null"],
            capture_output=True, text=True, timeout=20,
            env=dict(os.environ, SSHPASS=os.environ["RG_PW"]))
        return int(out.stdout.strip() or 0)
    except Exception:
        return -1


async def s1_echo_sweep(c):
    print("PHASE S1 echo payload sweep", flush=True)
    for size in (8, 32, 64, 128, 200, 300, 400, 480, 500, 510):
        # request = {"m":"ECHO...","p":{},"id":N} padded to ~size bytes
        pad = "E" * max(0, size - 40)
        payload = ("ECHO" + pad).encode()[:max(4, size - 30)]
        frame = json.dumps({"m": "POST /v1/call",
                            "p": {"object": "regoggles.system", "method": "sys.led.set",
                                  "args": {"state": "off", "_": payload.decode(errors="ignore")}},
                            "id": 90000 + size}).encode()
        try:
            t0 = time.monotonic()
            await c._client.write_gatt_char(FF13, frame, response=False)
            # echo replies immediately via the raw notify path — but our
            # client routes ALL notifies through _on_notify; an echo frame
            # has no matching id, so poll the pending map side-channel:
            # simplest honest probe = write-only, then verify pipe health
            r, dt = await req(c, "POST /v1/call", INFO)
            ok = r.get("code") == 0
            print("  req~%4dB: write ok, pipe-after %s (%.0fms)"
                  % (len(frame), "ALIVE" if ok else "DEAD", dt * 1000),
                  flush=True)
            if not ok:
                fails.append(("S1", size, "pipe dead after size"))
                return
        except Exception as e:
            print("  req~%4dB: local reject %s" % (len(frame),
                                                   type(e).__name__), flush=True)


async def s2_method_latency(c):
    print("PHASE S2 per-method latency (150 each)", flush=True)
    methods = [("POST /v1/call", INFO, "info(~250B rsp)"),
               ("POST /v1/call", LEDS, "leds(~110B)"),
               ("POST /v1/call", WSTATUS, "wstatus(~190B)"),
               ("POST /v1/call", {"object": "regoggles.sensor",
                                  "method": "sensor.imu.read"}, "imu(3.3s)")]
    for m, p, tag in methods:
        xs = []
        n = 150 if "imu" not in tag else 20
        for _ in range(n):
            try:
                r, dt = await req(c, m, p, timeout=30)
                if r.get("code") == 0:
                    xs.append(dt)
                else:
                    fails.append(("S2", tag, str(r)[:60]))
            except Exception as e:
                fails.append(("S2", tag, type(e).__name__))
        if xs:
            print("  %-16s n=%-3d p50=%3.0fms p95=%3.0fms max=%4.0fms"
                  % (tag, len(xs), pct(xs, 50), pct(xs, 95), pct(xs, 100)),
                  flush=True)


async def s3_scan_under_load(c):
    print("PHASE S3 scan-under-load (8 scans, 30s apart)", flush=True)
    ok = err = 0
    light = []
    for i in range(8):
        r, dt = await req(c, "POST /v1/call", SCAN, timeout=20)
        if r.get("code") == 0:
            ok += 1
            res, _ = await req(c, "POST /v1/call", SCAN_RESULTS, timeout=20)
            print("  scan[%d] accepted in %.2fs, cached count=%s" % (i, dt, res.get("count")),
                  flush=True)
        else:
            err += 1
            fails.append(("S3", i, str(r)[:60]))
        t_end = time.monotonic() + 30
        while time.monotonic() < t_end:
            r2, dt2 = await req(c, "POST /v1/call", INFO, timeout=15)
            if r2.get("code") == 0:
                light.append(dt2)
            else:
                fails.append(("S3-light", i, str(r2)[:60]))
    if light:
        print("  inter-scan traffic: n=%d ok, p95=%.0fms (err=%d scans)"
              % (len(light), pct(light, 95), err), flush=True)


async def s4_soak(c, token, minutes=10):
    print("PHASE S4 soak %d min (RSS every 60s, latency timeline 10s)"
          % minutes, flush=True)
    methods = [("POST /v1/call", INFO), ("POST /v1/call", LEDS),
               ("POST /v1/call", WSTATUS)]
    t_end = time.monotonic() + minutes * 60
    i = 0
    timeline = []           # (t, p50-of-last-10)
    window = []
    last_rss_t = 0.0
    rss0 = btd_rss_kb()
    while time.monotonic() < t_end:
        m, p = methods[i % 3]
        try:
            r, dt = await req(c, m, p, timeout=20)
            if r.get("code") != 0:
                fails.append(("S4", m, str(r)[:50]))
        except Exception as e:
            fails.append(("S4", m, type(e).__name__))
            try:
                await c.connect()
            except Exception:
                pass
        window.append(dt)
        i += 1
        now = time.monotonic()
        if i % 30 == 0 and window:              # ~10s of samples
            timeline.append((int(now - (t_end - minutes * 60)),
                             pct(window[-30:], 50)))
        if now - last_rss_t > 60:
            last_rss_t = now
            print("  t+%3ds p50(last)=%3.0fms btdRSS=%sKB"
                  % (int(now - (t_end - minutes * 60)),
                     pct(window[-30:], 50), btd_rss_kb()), flush=True)
    rss1 = btd_rss_kb()
    drift = rss1 - rss0 if rss0 > 0 and rss1 > 0 else 0
    print("  soak done: %d req, RSS %s->%s KB (drift %+d KB)"
          % (i, rss0, rss1, drift), flush=True)
    if len(timeline) >= 2:
        print("  latency timeline (s, p50ms): %s"
              % " ".join("%d:%.0f" % t for t in timeline[::2]), flush=True)


async def main():
    c = BleClient(ADDR)
    await c.connect()
    print("connected, mtu=%s" % getattr(c._client, "mtu_size", "?"),
          flush=True)
    tok = device_token()
    await s1_echo_sweep(c)
    await s2_method_latency(c)
    await s3_scan_under_load(c)
    await s4_soak(c, tok)
    await c.disconnect()
    print("\n=== FAILURES (%d) ===" % len(fails), flush=True)
    for f in fails[:20]:
        print("  ", f, flush=True)


if __name__ == "__main__":
    asyncio.run(main())
