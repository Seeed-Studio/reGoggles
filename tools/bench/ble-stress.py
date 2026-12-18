#!/usr/bin/env python3
"""BLE transparent-pipe stress harness (jump host, direct SDK — no proxy).

Phases (risk-ordered; the BLE pipe allows exactly ONE central, so all
phases run sequentially against one connection):
  A latency baseline     200x GET /system/info
  B throughput           1000x back-to-back + 50-task pipeline burst
  C payload boundary     wifi-list (near-508B response) x10, oversized
                         response path x3, >MTU request attempt
  D error injection      garbage/None/int/array/no-m JSON + raw bytes,
                        pipe verified alive after each
  E mixed cross-talk     300 mixed methods, response-shape verified
  F endurance            180s sustained mixed load
  G churn (LAST, risky)  20 clean cycles, 3 SIGKILL-self drops,
                        5 rounds of competing connects (yesterday's
                        latch suspect — controlled reproduction)

Prints one PHASE line per phase with metrics; exits non-zero only on
harness bugs, not on pipe failures (those are data).
"""
import asyncio
import json
import os
import subprocess
import sys
import time

from regoggles_ble import BleClient

ADDR = os.environ.get("RG_BLE_ADDR", "01:02:03:04:05:5D")   # per unit since WQ fw 2026120703: bt.status mac
FF13 = "0000ff13-0000-1000-8000-00805f9b34fb"

lat = []          # (phase, seconds) for all successful requests
errs = []         # (phase, kind, detail)


def pct(xs, p):
    if not xs:
        return 0.0
    xs = sorted(xs)
    return xs[min(len(xs) - 1, int(len(xs) * p / 100))]


def summary(tag, xs, extra=""):
    if xs:
        print(f"PHASE {tag}: n={len(xs)} rps={len(xs)/sum(xs):.1f} "
              f"min={min(xs)*1000:.0f}ms p50={pct(xs,50)*1000:.0f}ms "
              f"p95={pct(xs,95)*1000:.0f}ms max={max(xs)*1000:.0f}ms {extra}",
              flush=True)
    else:
        print(f"PHASE {tag}: NO SUCCESSFUL REQUESTS {extra}", flush=True)


# the pipe carries /v1/call only: these are the envelopes the phases use
INFO = {"object": "regoggles.system", "method": "sys.info", "args": {}}
LEDS = {"object": "regoggles.system", "method": "sys.led.list", "args": {}}
WSTATUS = {"object": "regoggles.network.wifi", "method": "wifi.status", "args": {}}
SCAN_RESULTS = {"object": "regoggles.network.wifi", "method": "wifi.scan.results", "args": {}}


async def req(c, m, p=None, timeout=15):
    t0 = time.monotonic()
    r = await c.request_async(m, p or {}, timeout)
    dt = time.monotonic() - t0
    # /v1/call nests the reply under result: lift it for the shape checks below
    if isinstance(r, dict) and isinstance(r.get("result"), dict):
        r = {**r, **r["result"]}
    return r, dt


async def phase_a(c):
    xs = []
    for _ in range(200):
        r, dt = await req(c, "POST /v1/call", INFO)
        if r.get("code") == 0:
            xs.append(dt)
        else:
            errs.append(("A", "code", str(r)[:80]))
    summary("A-latency", xs)
    return xs


async def phase_b(c):
    xs = []
    for _ in range(1000):
        r, dt = await req(c, "POST /v1/call", INFO)
        if r.get("code") == 0:
            xs.append(dt)
        else:
            errs.append(("B", "code", str(r)[:80]))
    summary("B-throughput", xs)

    # pipeline burst: 50 concurrent request_async (SDK lock serializes)
    t0 = time.monotonic()
    tasks = [asyncio.create_task(req(c, "POST /v1/call", INFO)) for _ in range(50)]
    res = await asyncio.gather(*tasks, return_exceptions=True)
    ok = sum(1 for r in res if not isinstance(r, Exception)
             and r[0].get("code") == 0)
    for r in res:
        if isinstance(r, Exception):
            errs.append(("B", "pipeline-exc", str(r)[:80]))
    dt = time.monotonic() - t0
    print(f"PHASE B-pipeline: 50 queued -> {ok}/50 ok in {dt:.1f}s "
          f"({50/dt:.1f}/s serialized)", flush=True)


async def phase_c(c):
    xs = []
    sizes = []
    await req(c, "POST /v1/call", {"object": "regoggles.network.wifi", "method": "wifi.scan", "args": {}}, timeout=20)
    for i in range(10):
        r, dt = await req(c, "POST /v1/call", SCAN_RESULTS, timeout=45)
        if r.get("code") == 0 and "networks" in r:
            xs.append(dt)
            sizes.append(len(json.dumps(r, separators=(",", ":"))))
        else:
            errs.append(("C", "scan", str(r)[:80]))
    summary("C-bigpayload", xs, extra=f"resp_bytes={'/'.join(map(str, sizes))}")

    # oversized RESPONSE path: a file-library page exceeds 508 B
    # -> the bridge fragments it (code 0), never answers code 2, never dies
    for i in range(3):
        r, dt = await req(c, "POST /v1/call",
                          {"object": "regoggles.files",
                           "method": "files.list", "args": {"limit": 50}}, timeout=45)
        code = r.get("code")
        print(f"PHASE C-oversized[{i}]: code={code} "
              f"({'fragmented-ok' if code == 0 else 'UNEXPECTED: ' + str(r)[:60]})",
              flush=True)
        if code != 0:
            errs.append(("C", "oversized", str(r)[:80]))

    # >MTU request: GATT write command caps at MTU-3; expect a local error,
    # never a wedged pipe
    mtu = getattr(c._client, "mtu_size", "?")
    try:
        big = json.dumps({"m": "POST /v1/call", "p": {"object": "regoggles.network.wifi", "method": "wifi.sta.connect",
                                                       "args": {"ssid": "S" * 600, "psk": "P" * 600}}, "id": 99999}).encode()
        await c._client.write_gatt_char(FF13, big, response=False)
        print(f"PHASE C-bigreq: {len(big)}B write ACCEPTED (mtu={mtu}) "
              "— unexpected, verify pipe", flush=True)
    except Exception as e:
        print(f"PHASE C-bigreq: {len(big)}B write rejected locally "
              f"(mtu={mtu}): {type(e).__name__}", flush=True)
    r, dt = await req(c, "POST /v1/call", INFO)
    print(f"PHASE C-after: pipe alive={r.get('code') == 0}", flush=True)


async def phase_d(c):
    garbage = [b"3", b"garbage", b"42", b"[1,2,3]",
               b'{"no_m":true}', b'\x00\x01\x02\xff',
               b'{"m":"GET /system/info","p":{"x":1},"id":1}']   # a non-/v1/call method: refused, pipe alive
    ok_after = 0
    for i, g in enumerate(garbage):
        try:
            await c._client.write_gatt_char(FF13, g, response=False)
        except Exception as e:
            errs.append(("D", "write", str(e)[:60]))
        # pipe must still serve the next good request
        r, dt = await req(c, "POST /v1/call", INFO)
        if r.get("code") == 0:
            ok_after += 1
        else:
            errs.append(("D", f"dead-after-garbage[{i}]", str(r)[:60]))
    # id-type abuse via the JSON path (btd must not die: '不能死')
    for bad in [42, None, [1], {"m": 5}, {"m": "x", "id": {"deep": 1}}]:
        try:
            raw = json.dumps(bad).encode()
        except Exception:
            continue
        try:
            await c._client.write_gatt_char(FF13, raw, response=False)
        except Exception:
            pass
        r, dt = await req(c, "POST /v1/call", INFO)
        if r.get("code") != 0:
            errs.append(("D", "dead-after-badjson", str(bad)[:40]))
    print(f"PHASE D-errors: pipe alive after all {len(garbage) + 5} "
          f"abuses: {ok_after}/{len(garbage)} + badjson-checks", flush=True)


async def phase_e(c):
    methods = [("POST /v1/call", INFO, lambda r: "model" in r),
               ("POST /v1/call", LEDS, lambda r: "leds" in r),
               ("POST /v1/call", WSTATUS, lambda r: "ssid" in r)]
    xs, bad = [], 0
    for i in range(300):
        m, p, check = methods[i % 3]
        r, dt = await req(c, m, p)
        if r.get("code") == 0 and check(r):
            xs.append(dt)
        else:
            bad += 1
            errs.append(("E", "cross-talk-or-fail",
                         f"{m} -> {str(r)[:70]}"))
    summary("E-mixed", xs, extra=f"bad={bad}/300")


async def phase_f(c, seconds=180):
    methods = [("POST /v1/call", INFO, lambda r: "model" in r),
               ("POST /v1/call", LEDS, lambda r: "leds" in r),
               ("POST /v1/call", WSTATUS, lambda r: "ssid" in r)]
    t_end = time.monotonic() + seconds
    xs, bad, i = [], 0, 0
    while time.monotonic() < t_end:
        m, p, check = methods[i % 3]
        try:
            r, dt = await req(c, m, p)
            if r.get("code") == 0 and check(r):
                xs.append(dt)
            else:
                bad += 1
                errs.append(("F", "fail", f"{m} -> {str(r)[:60]}"))
        except Exception as e:
            bad += 1
            errs.append(("F", "exc", str(e)[:60]))
            try:
                await c.connect()
            except Exception:
                pass
        i += 1
    summary("F-endurance", xs, extra=f"bad={bad} over {seconds}s")


DIRTY = r'''
import os, signal, asyncio, sys
from regoggles_ble import BleClient
async def t():
    c = BleClient("01:02:03:04:05:5D")
    await c.connect()
    r = await c.request_async("POST /v1/call", {"object": "regoggles.system", "method": "sys.info", "args": {}}, timeout=10)
    print("connected+req ok:", r.get("code") == 0, flush=True)
    os.kill(os.getpid(), signal.SIGKILL)   # die with link open
asyncio.run(t())
'''

RACER = r'''
import asyncio, sys, time
from regoggles_ble import BleClient
async def t():
    c = BleClient("01:02:03:04:05:5D")
    for attempt in range(6):
        try:
            await asyncio.wait_for(c.connect(), timeout=15)
            r = await asyncio.wait_for(
                c.request_async("POST /v1/call", {"object": "regoggles.system", "method": "sys.info", "args": {}}, timeout=10), timeout=12)
            print("OK", r.get("code"), flush=True)
            await c.disconnect()
            return
        except Exception as e:
            print("retry", type(e).__name__, str(e)[:60], flush=True)
            await asyncio.sleep(1)
    print("RACER-FAILED", flush=True)
asyncio.run(t())
'''


async def pipe_alive():
    """Fresh short-lived client: the verdict after each risky sub-phase."""
    try:
        c = BleClient(ADDR)
        await asyncio.wait_for(c.connect(), timeout=15)
        r = await asyncio.wait_for(
            c.request_async("POST /v1/call", {"object": "regoggles.system", "method": "sys.info", "args": {}}, timeout=10), timeout=12)
        await c.disconnect()
        return r.get("code") == 0, f"{time.monotonic() and '' }code={r.get('code')}"
    except Exception as e:
        return False, f"{type(e).__name__}: {str(e)[:70]}"


async def phase_g():
    # G1: 20 clean connect/request/disconnect cycles
    ok = 0
    t0 = time.monotonic()
    for i in range(20):
        try:
            c = BleClient(ADDR)
            await asyncio.wait_for(c.connect(), timeout=15)
            r = await asyncio.wait_for(
                c.request_async("POST /v1/call", {"object": "regoggles.system", "method": "sys.info", "args": {}}, timeout=10), timeout=12)
            await c.disconnect()
            if r.get("code") == 0:
                ok += 1
        except Exception as e:
            errs.append(("G1", "cycle", str(e)[:60]))
    print(f"PHASE G1-cleanchurn: {ok}/20 ok in {time.monotonic()-t0:.0f}s",
          flush=True)

    # G2: 3 dirty drops — subprocess connects, requests, SIGKILLs itself
    for i in range(3):
        p = subprocess.run(
            [sys.executable, "-c", DIRTY],
            capture_output=True, text=True, timeout=60)
        alive, why = await pipe_alive()
        print(f"PHASE G2-dirtydrop[{i}]: out={p.stdout.strip()[:40]} "
              f"| pipe-after={alive} {why}", flush=True)
        if not alive:
            errs.append(("G2", "LATCHED-AFTER-DIRTY-DROP", why))
            return   # stop: the bench is latched, don't pile on

    # G3: 5 rounds of two competing connects (yesterday's latch suspect)
    for rnd in range(5):
        a = subprocess.Popen(
            [sys.executable, "-c", RACER],
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        b = subprocess.Popen(
            [sys.executable, "-c", RACER],
            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        ao = a.communicate(timeout=90)[0].strip().replace("\n", "|")[:60]
        bo = b.communicate(timeout=90)[0].strip().replace("\n", "|")[:60]
        await asyncio.sleep(2)
        alive, why = await pipe_alive()
        print(f"PHASE G3-race[{rnd}]: A({ao}) B({bo}) | pipe-after={alive} {why}",
              flush=True)
        if not alive:
            errs.append(("G3", "LATCHED-AFTER-RACE", why))
            return


async def main():
    c = BleClient(ADDR)
    await c.connect()
    print(f"harness connected, mtu={getattr(c._client, 'mtu_size', '?')}",
          flush=True)
    await phase_a(c)
    await phase_b(c)
    await phase_c(c)
    await phase_d(c)
    await phase_e(c)
    await phase_f(c)
    await c.disconnect()
    await phase_g()
    print("\n=== ERRORS ===", flush=True)
    for e in errs[:40]:
        print("  ", e, flush=True)
    print(f"total error entries: {len(errs)}", flush=True)


if __name__ == "__main__":
    asyncio.run(main())
