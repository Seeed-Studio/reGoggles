#!/usr/bin/env python3
"""Phase H — event interleave: does other UART traffic during BLE
transmission get handled correctly?

One BLE info-storm (BT svc frames) while, on the SAME UART:
  - LED toggles every 400ms via REST (CTRL svc frames)
  - the operator presses physical buttons (EVENT svc frames ->
    wq_keys -> inputd -> input.stats counters)

Verdict: storm must show 0 failures AND LED state must converge AND
key counters must advance AND the pipe must stay alive.
"""
import asyncio
import json
import os
import time
import urllib.request
import sys

from regoggles_ble import BleClient

DEV = "http://192.168.9.1:8080"
ADDR = os.environ.get("RG_BLE_ADDR", "01:02:03:04:05:5D")   # per unit since WQ fw 2026120703: bt.status mac
DURATION = 60


def rest(method, path, body=None, token=None):
    req = urllib.request.Request(DEV + path, method=method)
    req.add_header("Content-Type", "application/json")
    if token:
        req.add_header("Authorization", "Bearer " + token)
    data = json.dumps(body).encode() if body is not None else None
    with urllib.request.urlopen(req, data, timeout=10) as r:
        return json.loads(r.read())


def ubus(token, obj, meth, args=None):
    return rest("POST", "/v1/call", {"object": obj, "method": meth,
                                     "args": args or {}}, token)


async def main():
    tok = rest("POST", "/v1/auth/login",
               {"user": "root", "password": os.environ["RG_PW"]})["token"]
    stats0 = ubus(tok, "regoggles.input", "input.stats").get("result", {})
    leds0 = ubus(tok, "regoggles.system", "sys.led.list").get("result", {})
    print("baseline input.stats:", json.dumps(stats0)[:120], flush=True)
    print("baseline leds:", json.dumps(leds0)[:100], flush=True)

    c = BleClient(ADDR)
    await c.connect()
    print("BLE connected — storm + LED toggles + PRESS GLASSES BUTTONS NOW",
          flush=True)

    stop = time.monotonic() + DURATION
    storm = {"n": 0, "ok": 0, "err": 0, "lat": []}
    led = {"n": 0, "err": 0}

    async def ble_storm():
        while time.monotonic() < stop:
            try:
                t0 = time.monotonic()
                r = await c.request_async("POST /v1/call", {"object": "regoggles.system", "method": "sys.info", "args": {}}, timeout=15)
                storm["n"] += 1
                if r.get("code") == 0:
                    storm["ok"] += 1
                    storm["lat"].append(time.monotonic() - t0)
                else:
                    storm["err"] += 1
            except Exception as e:
                storm["n"] += 1
                storm["err"] += 1
                print("  storm exc:", type(e).__name__, str(e)[:60],
                      flush=True)

    def led_toggle():
        # run in executor threads: blocking REST off the asyncio loop
        import threading
        def run():
            state = "on"
            while time.monotonic() < stop:
                try:
                    ubus(tok, "regoggles.system", "sys.led.set",
                         {"state": state, "name": "wq:white"})
                    led["n"] += 1
                except Exception:
                    led["err"] += 1
                state = "off" if state == "on" else "on"
                time.sleep(0.4)
        t = threading.Thread(target=run, daemon=True)
        t.start()
        return t

    led_t = led_toggle()
    await ble_storm()
    led_t.join(timeout=5)
    await c.disconnect()

    lat = storm["lat"]
    lat.sort()
    stats1 = ubus(tok, "regoggles.input", "input.stats").get("result", {})
    leds1 = ubus(tok, "regoggles.system", "sys.led.list").get("result", {})
    wq_led = next((l for l in leds1.get("leds", [])
                   if l.get("name") == "wq:white"), {})

    def delta(a, b):
        """counters that advanced between snapshots"""
        out = {}
        for k, v in b.items():
            if isinstance(v, (int, float)) and isinstance(a.get(k), (int, float)):
                d = v - a[k]
                if d:
                    out[k] = f"+{d}"
        return out

    print(f"PHASE H-storm: n={storm['n']} ok={storm['ok']} "
          f"err={storm['err']} "
          f"p50={lat[len(lat)//2]*1000:.0f}ms "
          f"max={lat[-1]*1000:.0f}ms", flush=True)
    print(f"PHASE H-led: toggles={led['n']} err={led['err']} "
          f"final wq:white on={wq_led.get('on')}", flush=True)
    print(f"PHASE H-keys: input.stats delta={delta(stats0, stats1)}",
          flush=True)

    alive = await (lambda: asyncio.get_event_loop().run_until_complete(
        _probe())) if False else None  # placeholder, do inline below
    c2 = BleClient(ADDR)
    await c2.connect()
    r = await c2.request_async("POST /v1/call", {"object": "regoggles.system", "method": "sys.info", "args": {}}, timeout=10)
    await c2.disconnect()
    print(f"PHASE H-pipe-after: alive={r.get('code') == 0}", flush=True)


if __name__ == "__main__":
    asyncio.run(main())
