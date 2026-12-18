#!/usr/bin/env python3
"""BLE link soak — is the pipe still healthy after holding the link for a while?

Runs on a host with a BLE adapter and the glasses bonded (the jump host, bleak
installed), sharing the pipe code of ble-fulltest.py:

  python3 ble-soak.py [--addr MAC] [--minutes 60] [--every 5] [--log soak.jsonl]

One connection is held for the whole run, the way a phone keeps its link
(reconnect cycles are their own stress: ble-fulltest). Every `--every` seconds
one sys.info goes through the pipe, once a minute a paged files.list (a reply
that spans several notifications). Each sample is one JSON line in --log.
Reported as failures: a timeout, an error envelope, a link drop, and a gap
between two samples wider than 3x the interval — what a silent link loss or a
wedged daemon looks like. The link is then dropped and taken once more, so the
result covers the next connect too. Read-only: never writes, never removes the
bond. Exit code 0 iff nothing failed.
"""
from __future__ import annotations

import argparse
import asyncio
import importlib.util
import json
import pathlib
import sys
import time

from bleak import BleakScanner

_spec = importlib.util.spec_from_file_location(
    "ble_fulltest", pathlib.Path(__file__).with_name("ble-fulltest.py"))
_ft = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_ft)

CALLS = {
    # kind: (object, method, args, reply predicate)
    "sys.info": ("system", "sys.info", {},
                 lambda r: r.get("model") == "reGoggles" and isinstance(r.get("uptime_s"), int)),
    "files.list": ("files", "files.list", {"limit": 20},
                   lambda r: isinstance(r.get("recordings"), list) and isinstance(r.get("total"), int)),
}


def pct(v, q):
    return v[min(len(v) - 1, int(len(v) * q))] if v else float("nan")


def top(v):
    return v[-1] if v else float("nan")


def stamp():
    return time.strftime("%H:%M:%S")


async def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--addr", default=None)
    ap.add_argument("--minutes", type=float, default=60)
    ap.add_argument("--every", type=float, default=5)
    ap.add_argument("--listing-every", type=float, default=60)
    ap.add_argument("--timeout", type=float, default=15)
    ap.add_argument("--log", default="")
    a = ap.parse_args()

    addr = a.addr
    if not addr:
        devs = await BleakScanner.discover(timeout=10)
        hits = [d for d in devs if (d.name or "").lower().startswith("regoggles")]
        if not hits:
            print("FAIL scan does not find the glasses")
            return 1
        addr = hits[0].address
    log = open(a.log, "a") if a.log else None
    lat = {k: [] for k in CALLS}       # per kind, in call order (sorted for the percentiles)
    counts = {k: 0 for k in CALLS}
    failures = []          # (time, what)
    drops = 0
    last_sample = None
    max_gap = 0.0
    p = _ft.Pipe(addr)
    t0 = time.time()

    async def link(label):
        nonlocal drops
        t = time.time()
        try:
            await p.connect()
        except Exception as e:
            failures.append((stamp(), "%s: %s" % (label, repr(e)[:100])))
            print("FAIL %s (%s)" % (label, repr(e)[:100]), flush=True)
            return False
        print("PASS %s (%.1fs)" % (label, time.time() - t), flush=True)
        return True

    async def call(kind):
        nonlocal drops, last_sample, max_gap
        obj, meth, args, good = CALLS[kind]
        now = time.time()
        if last_sample is not None:
            max_gap = max(max_gap, now - last_sample)
        last_sample = now
        detail = ""
        try:
            if not p.cl or not p.cl.is_connected:
                raise ConnectionError("link dropped")
            r = await p.req("POST /v1/call", {"object": "regoggles." + obj, "method": meth,
                                              "args": args}, timeout=a.timeout)
            res = r.get("result") if r.get("code") == 0 else None
            if r.get("code") != 0 or not good(res if isinstance(res, dict) else {}):
                detail = "reply %s" % str(r)[:100]
        except asyncio.TimeoutError:
            detail = "no reply in %.0fs" % a.timeout
        except Exception as e:
            detail = repr(e)[:100]
        dt = time.time() - now
        counts[kind] += 1
        lat[kind].append(dt)
        ok = not detail
        if not ok:
            failures.append((stamp(), "%s: %s" % (kind, detail)))
            print("FAIL %s at %s: %s" % (kind, stamp(), detail), flush=True)
        if log:
            log.write(json.dumps({"t": round(now - t0, 1), "kind": kind, "ok": ok,
                                  "s": round(dt, 3), "detail": detail}) + "\n")
            log.flush()
        if not p.cl or not p.cl.is_connected:
            drops += 1
            print("   link dropped at %s — reconnecting" % stamp(), flush=True)
            await link("reconnect after drop")
        return ok

    if not await link("connect"):
        return 1
    deadline = time.time() + a.minutes * 60
    next_listing = time.time()          # one listing right away, then on cadence
    while time.time() < deadline:
        await call("sys.info")
        if time.time() >= next_listing:
            await call("files.list")
            next_listing += a.listing_every
        # keep the cadence from drifting by the call's own duration
        wait = a.every - ((time.time() - t0) % a.every)
        await asyncio.sleep(max(0.0, min(wait, a.every)))

    # a drop during the last sleep has no sample after it to notice it
    if not p.cl or not p.cl.is_connected:
        drops += 1
        failures.append((stamp(), "link dropped before the end"))
        print("FAIL link dropped before the end", flush=True)
    span = time.time() - t0
    if max_gap > 3 * a.every + a.timeout:
        failures.append((stamp(), "largest gap between samples %.0fs" % max_gap))
        print("FAIL largest gap between samples %.0fs (cadence %.0fs)" % (max_gap, a.every), flush=True)
    else:
        print("PASS cadence held (largest gap %.1fs, every %.0fs)" % (max_gap, a.every), flush=True)

    await p.disconnect()
    await asyncio.sleep(3)
    fresh = await link("reconnect after the soak") and await call("sys.info")

    for v in lat.values():
        v.sort()
    print("\n=== soak %.0f min: %d sys.info (p50 %.0f ms, p95 %.0f ms, max %.0f ms), "
          "%d files.list (p50 %.0f ms, max %.0f ms), %d link drops, %d failures; %s ==="
          % (span / 60, counts["sys.info"], pct(lat["sys.info"], .5) * 1000,
             pct(lat["sys.info"], .95) * 1000, top(lat["sys.info"]) * 1000,
             counts["files.list"], pct(lat["files.list"], .5) * 1000,
             top(lat["files.list"]) * 1000, drops, len(failures),
             "link fine afterwards" if fresh else "RECONNECT FAILED"))
    for when, what in failures[:40]:
        print("   FAIL %s | %s" % (when, what))
    if log:
        log.close()
    await p.disconnect()
    return 0 if not failures and fresh else 1


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
