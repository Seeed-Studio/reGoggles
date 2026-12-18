#!/usr/bin/env python3
"""BLE events over the pipe — bt.events {on, filter} and {"event","data"} pushes.

Runs on the jump host (bleak, direct GATT 0xFF11). What it proves:

  1. subscription: off → on; bt.status.bridge.events mirrors it; bad args → 400
  2. delivery on the same notify characteristic: sys.stats (periodic),
     bt.state (pairing window open/expiry), capture.state (a short capture),
     input.key.<code> (injected over the pipe itself)
  3. filter: only matching names arrive; imu.samples never
  4. a burst of events never costs a reply (requests during the burst all answer)
  5. off → nothing more arrives
  6. the subscription survives a disconnect; events while away are dropped, counted

Usage:  RG_PW=<root password> python3 ble-events.py [--addr MAC]
Exit code 0 only if every check passes.
"""
from __future__ import annotations

import argparse
import asyncio
import importlib.util
import json
import os
import statistics
import sys
import time

from bleak import BleakClient

_spec = importlib.util.spec_from_file_location(
    "ft", os.path.join(os.path.dirname(os.path.abspath(__file__)), "ble-fulltest.py"))
ft = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(ft)

FF12 = ft.FF12
RESULTS: list[tuple[str, bool, str]] = []


def check(name: str, ok: bool, detail="") -> bool:
    RESULTS.append((name, bool(ok), str(detail)[:100]))
    print("%s %-62s %s" % ("PASS" if ok else "FAIL", name, str(detail)[:100]), flush=True)
    return bool(ok)


def section(t: str):
    print("\n== %s ==" % t, flush=True)


def res(r: dict) -> dict:
    """A /v1/call reply nests the method's result under "result"."""
    r = r if isinstance(r, dict) else {}
    return r.get("result") if isinstance(r.get("result"), dict) else r


class Ev:
    """Event bookkeeping on top of the Pipe: arrival times + waiting."""

    def __init__(self, pipe):
        self.p = pipe
        self.seen: list[tuple[float, dict]] = []
        self.marks: dict[str, int] = {}

    def pump(self) -> int:
        n = len(self.p.events) - len(self.seen)
        now = time.monotonic()
        for j in self.p.events[len(self.seen):]:
            self.seen.append((now, j))
        return n

    def since(self, mark: str) -> list[dict]:
        self.pump()
        i = self.marks.get(mark, 0)
        return [j for _t, j in self.seen[i:]]

    def mark(self, name: str):
        self.pump()
        self.marks[name] = len(self.seen)

    async def wait(self, pred, timeout: float) -> dict | None:
        """The first event landing from now on that satisfies pred."""
        t0 = time.monotonic()
        while True:
            self.pump()
            for t, j in self.seen:
                if t >= t0 and pred(j):
                    return j
            if time.monotonic() - t0 >= timeout:
                return None
            await asyncio.sleep(0.05)


async def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--addr", default=os.environ.get("RG_BLE_ADDR", "01:02:03:04:05:5D"))
    a = ap.parse_args()
    pw = os.environ.get("RG_PW")
    if not pw:
        print("RG_PW (root password) required", file=sys.stderr)
        return 2

    p = ft.Pipe(a.addr)
    p.cl = BleakClient(a.addr)
    await p.cl.connect()
    await p.cl.start_notify(FF12, p.on_notify)
    r = await ft.call(p, "auth", "auth.login", {"user": "root", "password": pw})
    if r.get("code") != 0:
        check("login over the pipe", False, r)
        return 1
    ev = Ev(p)

    section("1. subscription")
    r = await ft.call(p, "bt", "bt.events", {"on": False})
    check("bt.events {on:false} → off", r.get("code") == 0 and res(r).get("on") is False, r)
    r = await ft.call(p, "bt", "bt.events", {"on": True})
    check("bt.events {on:true} → on, default filter *, imu.samples excluded",
          r.get("code") == 0 and res(r).get("on") is True and res(r).get("filter") == ["*"]
          and res(r).get("excluded") == ["imu.samples"], r)
    r = await ft.call(p, "bt", "bt.status")
    br = res(r).get("bridge", {}).get("events", {})
    check("bt.status.bridge.events mirrors the subscription",
          br.get("on") is True and br.get("filter") == ["*"], br)
    r = await ft.call(p, "bt", "bt.events", {"on": "yes"})
    check("bt.events on:'yes' → 400 E_INVAL", r.get("status") == 400, r)
    r = await ft.call(p, "bt", "bt.events", {"on": True, "filter": "bt.*"})
    check("bt.events filter:'bt.*' (not a list) → 400 E_INVAL", r.get("status") == 400, r)

    section("2. delivery")
    ev.mark("s2")
    j = await ev.wait(lambda j: j.get("event") == "sys.stats" and "cpu_pct" in j.get("data", {}), 6)
    check("sys.stats (every 3 s) arrives as a push", j is not None, j and j.get("event"))
    t_open = time.monotonic()
    r = await ft.call(p, "bt", "bt.pairing.open", {"window_s": 3})
    j = await ev.wait(lambda j: j.get("event") == "bt.state", 5)
    check("bt.pairing.open → bt.state push", j is not None and (j.get("data") or {}).get("remaining_s", 0) > 0,
          j and json.dumps(j.get("data"))[:80])
    j = await ev.wait(lambda j: j.get("event") == "bt.state" and not (j.get("data") or {}).get("remaining_s"), 8)
    check("window expiry → bt.state again (remaining_s 0)", j is not None, j and json.dumps(j.get("data"))[:80])
    cams = res(await ft.call(p, "camera", "camera.list", {})).get("cameras", [])
    present = [c["id"] for c in cams if isinstance(c, dict) and c.get("present")]
    biggest = max((len(json.dumps(j)) for j in ev.since("s2")), default=0)
    frag_before = p.frag_frames
    if present:
        ev.mark("cap")
        t0 = time.monotonic()
        r = await ft.call(p, "capture", "capture.start", {"types": ["video%s" % present[0], "audio", "imu0"], "duration_s": 4}, timeout=30)
        states = []
        while time.monotonic() - t0 < 12:
            await asyncio.sleep(0.5)
            states = [j for j in ev.since("cap") if j.get("event") == "capture.state"]
            if any((j.get("data") or {}).get("active") is False for j in states):
                break
        names = [(j.get("data") or {}).get("state") for j in states]
        # the composer publishes no "starting" state: the
        # first capture.state of a session is "recording"
        check("capture.start/stop → capture.state pushes through the whole session",
              r.get("code") == 0 and {"recording", "closed"} <= set(names), names)
        other = sorted({j.get("event") for j in ev.since("cap")} - {"capture.state", "sys.stats"})
        print("   other events during the capture: %s" % ", ".join(other))
        biggest = max([biggest] + [len(json.dumps(j)) for j in ev.since("cap")])
    else:
        print("   no camera present: capture.state not exercised")
    print("   largest event seen: %d B (reassembled); eid fragments: %d" % (biggest, p.frag_frames - frag_before))

    section("3. filter")
    r = await ft.call(p, "bt", "bt.events", {"on": True, "filter": ["bt.*"]})
    check("bt.events {filter:[bt.*]} → on with that filter", res(r).get("filter") == ["bt.*"], r)
    ev.mark("s3")
    await ft.call(p, "bt", "bt.pairing.open", {"window_s": 2})
    j = await ev.wait(lambda j: j.get("event") == "bt.state", 5)
    check("a matching event still arrives (bt.state)", j is not None, j and j.get("event"))
    await asyncio.sleep(4)
    got = sorted({jj.get("event") for jj in ev.since("s3")})
    check("non-matching ones are held back (no sys.stats in 4 s)", "sys.stats" not in got, got)
    r = await ft.call(p, "bt", "bt.events", {"on": True})
    j = await ev.wait(lambda j: j.get("event") == "sys.stats", 6)
    check("default filter back → sys.stats flows again", j is not None, j and j.get("event"))

    section("4. events never cost a reply")
    ev.mark("s4")
    lat = []
    bad = 0
    for i in range(30):
        t = time.monotonic()
        r = await ft.call(p, "input", "input.inject", {"type": "key", "id": 1, "action": "tap"}, timeout=10)
        lat.append(time.monotonic() - t)
        if r.get("code") != 0:
            bad += 1
    await asyncio.sleep(2)
    keys = [jj for jj in ev.since("s4") if str(jj.get("event", "")).startswith("input.key.")]
    over = [jj for jj in ev.since("s4") if jj.get("event") == "ble.overflow"]
    check("30 requests during an event burst: every reply code 0", bad == 0, "%d bad" % bad)
    check("reply p50 under 1 s with events flowing", statistics.median(lat) < 1.0, "%.0f ms" % (statistics.median(lat) * 1000))
    check("the injected key events came back as pushes", len(keys) >= 20, "%d of 30 (+%d overflow notices)" % (len(keys), len(over)))

    section("5. off")
    r = await ft.call(p, "bt", "bt.events", {"on": False})
    ev.mark("s5")
    await asyncio.sleep(4.5)
    got = sorted({jj.get("event") for jj in ev.since("s5")} - {"ble.overflow"})
    check("after {on:false} nothing arrives for 4.5 s", res(r).get("on") is False and not got, got)

    section("6. across a disconnect")
    await ft.call(p, "bt", "bt.events", {"on": True})
    await p.disconnect()
    await asyncio.sleep(6)
    await p.connect()               # connect() re-registers the notify handler
    for _ in range(3):              # the first request after a re-link can be lost on this bench
        try:
            r = await ft.call(p, "auth", "auth.login", {"user": "root", "password": pw}, timeout=8)
            break
        except asyncio.TimeoutError:
            pass
    ev.mark("s6")
    j = await ev.wait(lambda j: j.get("event") == "sys.stats", 7)
    check("subscription survives the reconnect (sys.stats again)", j is not None, j and j.get("event"))
    r = await ft.call(p, "bt", "bt.status")
    br = res(r).get("bridge", {}).get("events", {})
    check("events while away were dropped and counted", br.get("on") is True and br.get("dropped", 0) >= 1, br)
    await ft.call(p, "bt", "bt.events", {"on": False})
    await p.disconnect()

    failed = [n for n, ok, _d in RESULTS if not ok]
    print("\n==== %d checks, %d passed, %d failed ====" % (len(RESULTS), len(RESULTS) - len(failed), len(failed)))
    for n in failed:
        print("   FAIL", n)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
