#!/usr/bin/env python3
"""bt-check.py — unified over-the-air Bluetooth (BLE GATT 0xFF11) acceptance suite.

Runs on a host with a BLE adapter (jump host: python3) against
live reGoggles glasses over real RF. Covers:

  1. Discovery & GATT layout (0xFF11 / FF13 write / FF12 notify)
  2. Core /v1/call reads + multi-KB fragmented replies (sys.versions, camera.list,
     sys.thermal, audio.status, files.storage, tof.status, wifi.status)
  3. Wire robustness: 400/404/409 envelopes, malformed JSON recovery
  4. Out-of-band control over BLE: pairing window, LED toggle, short IMU capture
     (+ 409 busy check + delete), Wi-Fi AP stop/start rescue
  5. FF12 real-time event pushes: sys.stats, injected input.key.*, filter,
     concurrent request/event interleaving, unsubscribe
  6. Reconnect stability: 5 consecutive disconnect -> reconnect cycles + event
     re-subscribe after reconnect
  7. Latency soak: 20 sequential calls (0 timeouts, p50/p95 reported)

Usage:
  python3 tools/bench/bt-check.py [--addr MAC] [--cycles 5] [--soak 20] [--no-wifi-rescue]
"""
from __future__ import annotations

import argparse
import asyncio
import base64
import json
import statistics
import subprocess
import sys
import time

from bleak import BleakClient, BleakScanner

FF11 = "0000ff11-0000-1000-8000-00805f9b34fb"
FF13 = "0000ff13-0000-1000-8000-00805f9b34fb"
FF12 = "0000ff12-0000-1000-8000-00805f9b34fb"

RESULTS: list[tuple[str, bool, str]] = []


def check(name: str, ok: bool, detail: str = "") -> bool:
    RESULTS.append((name, bool(ok), str(detail)[:120]))
    print("%s %-60s %s" % ("PASS" if ok else "FAIL", name, str(detail)[:120]), flush=True)
    return bool(ok)


def section(title: str) -> None:
    print("\n== %s ==" % title, flush=True)


class BlePipe:
    def __init__(self, addr: str):
        self.addr = addr
        self.cl: BleakClient | None = None
        self.pending: dict[int, asyncio.Future] = {}
        self.frag: dict = {}
        self.events: list[dict] = []
        self.raw_frames = 0
        self.frag_frames = 0
        self.reassembled = 0
        self.nid = 1
        self.lock = asyncio.Lock()

    def on_notify(self, _sender, data: bytearray) -> None:
        self.raw_frames += 1
        try:
            j = json.loads(data.decode(errors="replace"))
        except Exception:
            return
        rid = j.get("id")
        key = ("id", rid) if "id" in j else ("eid", j.get("eid"))
        if "seq" in j and "d" in j:
            acc = self.frag.setdefault(key, {})
            acc[int(j["seq"])] = j["d"]
            self.frag_frames += 1
            if len(acc) < int(j.get("total", 0)):
                return
            raw = base64.b64decode("".join(acc[k] for k in sorted(acc)))
            del self.frag[key]
            try:
                j = json.loads(raw.decode(errors="replace"))
            except Exception:
                return
            self.reassembled += 1
        if "event" in j and "id" not in j:
            self.events.append(j)
            return
        fut = self.pending.pop(rid, None)
        if fut and not fut.done():
            fut.set_result(j)

    async def connect(self, tries: int = 6) -> None:
        last = "unknown"
        for i in range(tries):
            dev = await BleakScanner.find_device_by_address(self.addr, timeout=10)
            if dev is None:
                last = "not found in scan (try %d)" % (i + 1)
                await asyncio.sleep(1.5)
                continue
            self.cl = BleakClient(dev)
            try:
                await asyncio.wait_for(self.cl.connect(), timeout=25)
            except Exception as e:
                last = "connect: " + repr(e)[:70]
                if "br-connection-refused" in last and i == 0:
                    subprocess.run(["bluetoothctl", "remove", self.addr],
                                   capture_output=True, text=True)
                await asyncio.sleep(2.0)
                continue
            svcs = list(self.cl.services)
            if svcs and any(s.uuid == FF11 for s in svcs):
                try:
                    await asyncio.wait_for(self.cl.start_notify(FF12, self.on_notify), timeout=12)
                    return
                except Exception as e:
                    last = "start_notify (pair window closed / unbonded?): " + repr(e)[:70]
            else:
                last = "empty GATT table (try %d)" % (i + 1)
            try:
                await self.cl.disconnect()
            except Exception:
                pass
            await asyncio.sleep(2.0)
        raise ConnectionError(last)

    async def disconnect(self) -> None:
        if self.cl and self.cl.is_connected:
            try:
                await self.cl.disconnect()
            except Exception:
                pass
        self.cl = None

    async def write_raw(self, payload: bytes) -> None:
        if not self.cl or not self.cl.is_connected:
            raise ConnectionError("not connected")
        await self.cl.write_gatt_char(FF13, payload, response=False)

    async def req(self, m: str, p: dict | None = None, timeout: float = 20.0) -> dict:
        async with self.lock:
            rid = self.nid
            self.nid += 1
            body = json.dumps({"m": m, "p": p or {}, "id": rid}, separators=(",", ":")).encode()
            fut: asyncio.Future = asyncio.get_event_loop().create_future()
            self.pending[rid] = fut
            try:
                await self.cl.write_gatt_char(FF13, body, response=False)
                return await asyncio.wait_for(fut, timeout)
            finally:
                self.pending.pop(rid, None)

    async def call(self, obj: str, method: str, args: dict | None = None,
                   timeout: float = 20.0) -> tuple[int, dict | None, int | None, str | None, float]:
        t0 = time.monotonic()
        try:
            r = await self.req("POST /v1/call", {
                "object": "regoggles." + obj,
                "method": method,
                "args": args or {},
            }, timeout=timeout)
        except asyncio.TimeoutError:
            return -1, None, None, "TIMEOUT", time.monotonic() - t0
        dt = time.monotonic() - t0
        if r.get("code") == 0:
            res = r.get("result")
            return 0, res if isinstance(res, dict) else {"value": res}, 200, None, dt
        return int(r.get("code", -1)), r, r.get("status"), r.get("error"), dt


async def wait_event(pipe: BlePipe, start_idx: int, pred, timeout: float) -> dict | None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        for ev in pipe.events[start_idx:]:
            if pred(ev):
                return ev
        await asyncio.sleep(0.15)
    return None


async def run(a: argparse.Namespace) -> int:
    # ── 1. Discovery & GATT ─────────────────────────────────────────
    section("1. discovery & GATT link")
    addr = a.addr
    adv_name = ""
    if not addr:
        devs = await BleakScanner.discover(timeout=10)
        hits = [d for d in devs if (d.name or "").lower().startswith("regoggles")]
        check("BLE scan discovers reGoggles-*", bool(hits),
              [(d.name, d.address) for d in hits][:3])
        if not hits:
            return 1
        addr = hits[0].address
        adv_name = hits[0].name or ""
    else:
        check("using provided BLE address", True, addr)

    pipe = BlePipe(addr)
    try:
        await pipe.connect()
        check("GATT connect + FF11 service + FF12 notify", True, addr)
    except Exception as e:
        check("GATT connect + FF11 service + FF12 notify", False, repr(e))
        return 1

    try:
        # ── 2. Core reads & fragmented large replies ────────────────
        section("2. core reads & large fragmented replies (FF11)")
        code, info, st, err, dt = await pipe.call("system", "sys.info")
        check("sys.info over BLE", code == 0 and bool((info or {}).get("model")) and bool((info or {}).get("fw_version")),
              "model=%s fw=%s %.2fs" % ((info or {}).get("model"), (info or {}).get("fw_version"), dt))

        code, bt, st, err, dt = await pipe.call("bt", "bt.status")
        check("bt.status over BLE (bridge open + identity)",
              code == 0 and bool((bt or {}).get("bridge", {}).get("open")),
              "name=%s mac=%s" % ((bt or {}).get("name"), (bt or {}).get("mac")))
        if adv_name and bt and bt.get("name"):
            check("advertised BLE name matches bt.status", adv_name == bt.get("name"),
                  "%s vs %s" % (adv_name, bt.get("name")))

        code, thr, st, err, dt = await pipe.call("system", "sys.thermal")
        check("sys.thermal over BLE (incl. enabled)",
              code == 0 and isinstance((thr or {}).get("enabled"), bool) and (thr or {}).get("level") in (0, 1, 2, 3),
              "enabled=%s level=%s" % ((thr or {}).get("enabled"), (thr or {}).get("level")))

        frag0 = pipe.reassembled
        code, ver, st, err, dt = await pipe.call("system", "sys.versions", timeout=25)
        ver_len = len(json.dumps(ver)) if ver else 0
        check("sys.versions large fragmented reply reassembled",
              code == 0 and isinstance((ver or {}).get("services"), list) and len((ver or {}).get("services", [])) >= 8
              and pipe.reassembled > frag0,
              "%d B, %d frags total, %.2fs" % (ver_len, pipe.frag_frames, dt))

        code, cl, st, err, dt = await pipe.call("camera", "camera.list")
        cams = (cl or {}).get("cameras") or []
        cam0 = next((c for c in cams if c.get("id") == 0), {})
        check("camera.list over BLE (with kernel modes)",
              code == 0 and len(cam0.get("modes") or []) >= 1,
              "cam0 modes=%d" % len(cam0.get("modes") or []))

        code, aud, st, err, dt = await pipe.call("audio", "audio.status")
        check("audio.status over BLE", code == 0 and isinstance((aud or {}).get("mics"), list),
              "mics=%d" % len((aud or {}).get("mics") or []))

        code, fst, st, err, dt = await pipe.call("files", "files.storage")
        check("files.storage over BLE (reserve_mb + stop_mb)",
              code == 0 and "reserve_mb" in (fst or {}) and "stop_mb" in (fst or {}),
              fst)

        code, tof, st, err, dt = await pipe.call("tof", "tof.status")
        check("tof.status over BLE", code == 0 and "state" in (tof or {}), (tof or {}).get("state"))

        code, wf0, st, err, dt = await pipe.call("network.wifi", "wifi.status")
        check("wifi.status over BLE", code == 0 and "mode" in (wf0 or {}),
              "mode=%s ssid=%s" % ((wf0 or {}).get("mode"), (wf0 or {}).get("ssid")))

        # ── 3. Error envelopes & malformed frames ───────────────────
        section("3. error envelopes & malformed wire resilience")
        code, _, st, err, _ = await pipe.call("files", "files.delete", {"id": "no-such-ble-session"})
        check("404 E_NOENT envelope travels over BLE", code != 0 and st == 404 and err == "E_NOENT",
              (code, st, err))

        code, _, st, err, _ = await pipe.call("camera", "camera.stream.start", {"cam": 0, "main": {"w": 640, "h": 480}})
        check("400 E_INVAL envelope travels over BLE", code != 0 and st == 400 and err == "E_INVAL",
              (code, st, err))

        await pipe.write_raw(b"{not-valid-json\x00")
        await asyncio.sleep(0.4)
        code, info2, st, err, _ = await pipe.call("system", "sys.info")
        check("pipe recovers immediately after malformed JSON write", code == 0 and bool((info2 or {}).get("model")),
              (code, st, err))

        # ── 4. Out-of-band control & Wi-Fi rescue over BLE ──────────
        section("4. control & Wi-Fi rescue over BLE")
        # Pairing window
        was_auto = bool((bt or {}).get("auto_open"))
        code, pr, st, err, _ = await pipe.call("bt", "bt.pairing.open", {"window_s": 60})
        check("bt.pairing.open(60) over BLE", code == 0 and bool((pr or {}).get("open")), pr)
        if not was_auto:
            code, pr2, st, err, _ = await pipe.call("bt", "bt.pairing.open", {"window_s": 0})
            check("bt.pairing.open(0) closes window", code == 0 and (pr2 or {}).get("open") is False, pr2)

        # Short IMU capture lifecycle + 409 busy + delete
        await pipe.call("capture", "capture.stop", {})
        await asyncio.sleep(0.5)
        code, cap, st, err, _ = await pipe.call("capture", "capture.start", {"types": ["imu0"], "duration_s": 0})
        sid = (cap or {}).get("id", "")
        check("capture.start (imu0) over BLE", code == 0 and bool(sid), sid or (st, err))
        if sid:
            code2, _, st2, err2, _ = await pipe.call("capture", "capture.start", {"types": ["imu0"]})
            check("second concurrent capture.start -> 409 over BLE", code2 != 0 and st2 == 409 and err2 == "E_STATE",
                  (st2, err2))
            await asyncio.sleep(1.5)
            code3, _, st3, err3, _ = await pipe.call("capture", "capture.stop", {})
            check("capture.stop over BLE", code3 == 0, (st3, err3))
            for _ in range(12):
                await asyncio.sleep(0.5)
                _, cst, _, _, _ = await pipe.call("capture", "capture.status")
                if cst and not cst.get("active"):
                    break
            code4, dr, st4, err4, _ = await pipe.call("files", "files.delete", {"id": sid})
            check("files.delete session over BLE", code4 == 0 and (dr or {}).get("ok") is True, (st4, err4))

        # Out-of-band Wi-Fi AP stop/start rescue (when unit is in AP mode)
        if not a.no_wifi_rescue and (wf0 or {}).get("mode") == "ap":
            code, _, st, err, _ = await pipe.call("network.wifi", "wifi.ap.stop", {})
            await asyncio.sleep(3.0)
            _, wf1, _, _, _ = await pipe.call("network.wifi", "wifi.status")
            check("BLE Wi-Fi rescue: wifi.ap.stop -> mode none",
                  code == 0 and (wf1 or {}).get("mode") == "none", wf1)
            code, _, st, err, _ = await pipe.call("network.wifi", "wifi.ap.start", {})
            wf2 = {}
            for _ in range(15):
                await asyncio.sleep(1.0)
                _, wf2, _, _, _ = await pipe.call("network.wifi", "wifi.status")
                if (wf2 or {}).get("mode") == "ap":
                    break
            check("BLE Wi-Fi rescue: wifi.ap.start {} -> mode ap restored",
                  code == 0 and (wf2 or {}).get("mode") == "ap", wf2)

        # ── 5. FF12 real-time events & request/event interleaving ───
        section("5. FF12 real-time events & interleaving")
        ev_mark = len(pipe.events)
        code, evr, st, err, _ = await pipe.call("bt", "bt.events", {
            "on": True,
            "filter": ["sys.stats", "input.key.*", "sys.thermal"],
        })
        check("bt.events subscribe on", code == 0 and (evr or {}).get("on") is True, evr)

        _, bt_ev, _, _, _ = await pipe.call("bt", "bt.status")
        check("bt.status mirrors bridge.events = true",
              bool((bt_ev or {}).get("bridge", {}).get("events")), (bt_ev or {}).get("bridge"))

        got_stats = await wait_event(pipe, ev_mark, lambda e: e.get("event") == "sys.stats", 8.0)
        check("FF12 receives live sys.stats push", got_stats is not None,
              (got_stats or {}).get("event"))

        key_mark = len(pipe.events)
        code, _, st, err, _ = await pipe.call("input", "input.inject", {"type": "key", "id": 1, "action": "tap"})
        got_key = await wait_event(pipe, key_mark, lambda e: str(e.get("event", "")).startswith("input.key."), 6.0)
        check("FF12 receives injected input.key.* event", code == 0 and got_key is not None,
              (got_key or {}).get("event"))

        # Interleaving: 10 requests while injecting events every other call
        inter_mark = len(pipe.events)
        inter_ok = 0
        for i in range(10):
            if i % 2 == 0:
                c, _, _, _, _ = await pipe.call("input", "input.inject", {"type": "key", "id": 1, "action": "tap"})
            else:
                c, res, _, _, _ = await pipe.call("system", "sys.temp")
                if res and "cpu" not in res:
                    c = -1
            if c == 0:
                inter_ok += 1
        await asyncio.sleep(1.5)
        inter_evs = [e for e in pipe.events[inter_mark:] if str(e.get("event", "")).startswith("input.key.")]
        check("request/event interleaving (10/10 replies + >=4 pushed events)",
              inter_ok == 10 and len(inter_evs) >= 4,
              "replies=%d/10 key_events=%d" % (inter_ok, len(inter_evs)))

        code, ev_off, st, err, _ = await pipe.call("bt", "bt.events", {"on": False})
        await asyncio.sleep(0.5)
        off_mark = len(pipe.events)
        await asyncio.sleep(4.0)
        check("bt.events off stops FF12 pushes",
              code == 0 and (ev_off or {}).get("on") is False and len(pipe.events) == off_mark,
              "new_events=%d" % (len(pipe.events) - off_mark))

        # ── 6. Reconnect stability & re-subscribe ───────────────────
        section("6. reconnect stability (%d cycles) & re-subscribe" % a.cycles)
        reconn_ok = 0
        for cyc in range(a.cycles):
            await pipe.disconnect()
            await asyncio.sleep(1.5)
            try:
                await pipe.connect(tries=4)
                c, inf, _, _, _ = await pipe.call("system", "sys.info", timeout=15)
                if c == 0 and (inf or {}).get("model"):
                    reconn_ok += 1
            except Exception as e:
                print("   reconnect cycle %d err: %s" % (cyc + 1, e), flush=True)
        check("reconnect %d/%d cycles + sys.info ok" % (a.cycles, a.cycles),
              reconn_ok == a.cycles, "%d/%d" % (reconn_ok, a.cycles))

        re_mark = len(pipe.events)
        c, _, _, _, _ = await pipe.call("bt", "bt.events", {"on": True, "filter": ["sys.stats"]})
        got_re = await wait_event(pipe, re_mark, lambda e: e.get("event") == "sys.stats", 8.0)
        await pipe.call("bt", "bt.events", {"on": False})
        check("events re-subscribe works after reconnect", c == 0 and got_re is not None)

        # ── 7. Latency soak ─────────────────────────────────────────
        section("7. latency soak (%d calls)" % a.soak)
        lats = []
        soak_ok = 0
        for i in range(a.soak):
            obj, m = (("system", "sys.temp"), ("system", "sys.info"),
                      ("files", "files.storage"), ("bt", "bt.status"))[i % 4]
            c, _, _, _, dt = await pipe.call(obj, m, timeout=15)
            if c == 0:
                soak_ok += 1
                lats.append(dt * 1000.0)
        p50 = statistics.median(lats) if lats else 0.0
        p95 = sorted(lats)[int(len(lats) * 0.95)] if lats else 0.0
        mx = max(lats) if lats else 0.0
        check("latency soak %d/%d ok (0 timeouts)" % (a.soak, a.soak),
              soak_ok == a.soak,
              "p50=%.0fms p95=%.0fms max=%.0fms" % (p50, p95, mx))

        # ── 8. Optional WQ-local V881 power control over BLE (#227) ──
        if a.power_test:
            section("8. WQ-local V881 power control over BLE (WQ /v881/power)")
            r = await pipe.req("WQ /v881/power", {"action": "bad_act"}, timeout=10)
            check("WQ /v881/power rejects invalid action -> 400",
                  r.get("code") == 1 and r.get("status") == 400, r)
            r = await pipe.req("WQ /v881/power", {"action": "status"}, timeout=10)
            st0 = (r.get("result") or {})
            check("WQ /v881/power status -> power_on true",
                  r.get("code") == 0 and st0.get("power_on") is True, st0)

            r = await pipe.req("WQ /v881/power", {"action": "off"}, timeout=10)
            check("WQ /v881/power off accepted locally",
                  r.get("code") == 0 and (r.get("result") or {}).get("ok") is True, r)
            off_ok = False
            st_off = {}
            for _ in range(15):
                await asyncio.sleep(1.0)
                r = await pipe.req("WQ /v881/power", {"action": "status"}, timeout=10)
                st_off = r.get("result") or {}
                if st_off.get("v881_state") == "off" and st_off.get("power_on") is False:
                    off_ok = True
                    break
            check("V881 powered off while BLE companion stays alive", off_ok, st_off)

            r = await pipe.req("WQ /v881/power", {"action": "on"}, timeout=10)
            check("WQ /v881/power on accepted locally while V881 off",
                  r.get("code") == 0 and (r.get("result") or {}).get("ok") is True, r)
            back_ok = False
            info_back = None
            for _ in range(45):
                await asyncio.sleep(2.0)
                r = await pipe.req("WQ /v881/power", {"action": "status"}, timeout=10)
                if (r.get("result") or {}).get("v881_state") == "on":
                    c, info_back, _, _, _ = await pipe.call("system", "sys.info", timeout=10)
                    if c == 0 and (info_back or {}).get("uptime_s", 9999) < 120:
                        back_ok = True
                        break
            check("V881 booted back on & BLE tunnel recovered (fresh uptime)",
                  back_ok, (info_back or {}).get("uptime_s"))
    finally:
        try:
            await pipe.call("bt", "bt.events", {"on": False}, timeout=5)
        except Exception:
            pass
        await pipe.disconnect()

    passed = sum(1 for _, ok, _ in RESULTS if ok)
    failed = len(RESULTS) - passed
    print("\n==== %d checks, %d passed, %d failed ====" % (len(RESULTS), passed, failed), flush=True)
    return 0 if failed == 0 else 1


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--addr", default=None, help="BLE MAC (default: scan for reGoggles-*)")
    ap.add_argument("--cycles", type=int, default=5, help="disconnect/reconnect cycles")
    ap.add_argument("--soak", type=int, default=20, help="sequential soak calls")
    ap.add_argument("--no-wifi-rescue", action="store_true", help="skip AP stop/start over BLE")
    ap.add_argument("--power-test", action="store_true", help="test WQ-local V881 power off/on over BLE")
    return asyncio.run(run(ap.parse_args()))


if __name__ == "__main__":
    sys.exit(main())
