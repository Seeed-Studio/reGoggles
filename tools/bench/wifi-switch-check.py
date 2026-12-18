#!/usr/bin/env python3
"""wifi-switch-check — the router link and the hotspot switch in one call, in both consoles.

    RG_PW=<root password> python3 wifi-switch-check.py --host 192.168.9.1 [--open-ssid SSID]

Run it over the USB cable: the link that is switched away drops, and that must
not be this script's own connection. --open-ssid names an open network in range;
with it the unit really sits on a router link before it switches and the two
console steps run; without it only an in-flight join is switched.

  1. API: wifi.sta.connect while the hotspot runs is accepted in one call and
     the hotspot gives way; wifi.ap.start from the station is accepted in one
     call, answers first, then wifi.disconnected arrives and the hotspot is up
  2. debug console (/debug) on the router link: the hotspot switch asks first
     (the prompt says this page drops), then switches; on the hotspot, joining
     a network asks first, then the hotspot gives way
  3. user console (/) on the router link: the hotspot button asks first, then
     switches
  4. the unit is left in the mode it was found in; the network joined for the test is forgotten
Exit code 0 only if every executed check passed.
"""
from __future__ import annotations

import argparse
import asyncio
import base64
import json
import os
import re
import socket
import struct
import sys
import threading
import time
import urllib.error
import urllib.request

RESULTS: list[tuple[str, bool, str]] = []
BOGUS = "rg-no-such-ap"


def check(name: str, ok: bool, detail="") -> bool:
    RESULTS.append((name, bool(ok), str(detail)[:110]))
    print("%s %-66s %s" % ("PASS" if ok else "FAIL", name, str(detail)[:110]), flush=True)
    return bool(ok)


def skip(name: str, why: str) -> None:
    print("skip %-66s %s" % (name, why), flush=True)


class Api:
    def __init__(self, host: str, password: str):
        self.base = "http://%s" % host
        self.tok = ""
        st, r = self.call("regoggles.auth", "auth.login", {"user": "root", "password": password}, public=True)
        if st != 200 or not (r or {}).get("token"):
            raise SystemExit("login failed: %s %s" % (st, r))
        self.tok = r["token"]

    def call(self, obj: str, method: str, args=None, public: bool = False, timeout=20):
        body = json.dumps({"object": obj, "method": method, "args": args or {}}).encode()
        headers = {"Content-Type": "application/json"}
        if self.tok and not public:
            headers["Authorization"] = "Bearer " + self.tok
        req = urllib.request.Request(self.base + "/v1/call", data=body, headers=headers)
        try:
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                j = json.loads(resp.read())
                return resp.status, j.get("result", j)
        except urllib.error.HTTPError as e:
            try:
                return e.code, json.loads(e.read())
            except Exception:
                return e.code, {}

    def status(self) -> dict:
        st, r = self.call("regoggles.network.wifi", "wifi.status")
        return r if st == 200 and isinstance(r, dict) else {}


class Events:
    """raw websocket on /v1/events, read in a thread; drain() hands over what arrived"""

    def __init__(self, api: Api, flt: str):
        key = base64.b64encode(os.urandom(16)).decode()
        host = api.base.split("//", 1)[1]
        self.sk = socket.create_connection((host, 80), timeout=10)
        path = "/v1/events?filter=%s&token=%s" % (flt, api.tok)
        self.sk.sendall(("GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                         "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n" % (path, host, key)).encode())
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

    def drain(self) -> list[tuple[float, str, dict]]:
        out, self.ev = self.ev, []
        return out

    def close(self) -> None:
        self.alive = False
        try:
            self.sk.close()
        except OSError:
            pass


def wait_mode(api: Api, want: str, timeout: float, ssid: str | None = None, leave: str | None = None):
    """mode == want (with ssid when given), or — leave set — just not that mode any more"""
    t0 = time.time()
    st: dict = {}
    while time.time() - t0 < timeout:
        st = api.status()
        if leave is not None:
            if st.get("mode") != leave:
                return True, st, time.time() - t0
        elif st.get("mode") == want and (ssid is None or st.get("ssid") == ssid) \
                and (want != "ap" or st.get("ssid")):
            return True, st, time.time() - t0
        time.sleep(0.5)
    return False, st, time.time() - t0


def says_page_drops(dialog_text: str) -> bool:
    t = dialog_text.lower()
    return "掉线" in t or "goes offline" in t or "drop" in t or "disconnect" in t


async def consoles(api: Api, u: str, user: str, pw: str, open_ssid: str) -> None:
    from playwright.async_api import async_playwright

    hot = re.compile("个人热点|Hotspot")
    async with async_playwright() as p:
        b = await p.chromium.launch()
        # ── debug console: on the router link, switch to the hotspot ──
        ctx = await b.new_context(viewport={"width": 1280, "height": 900})
        pg = await ctx.new_page()
        errs: list[str] = []
        pg.on("pageerror", lambda e: errs.append("pageerror: " + str(e)[:160]))
        pg.on("console", lambda m: errs.append("console: " + m.text[:160]) if m.type == "error" else None)
        await pg.goto(u + "/debug", timeout=30000)
        await pg.wait_for_timeout(1200)
        vis = pg.locator("#login input:visible")
        await vis.nth(0).fill(user)
        await vis.nth(1).fill(pw)
        await pg.locator("#login button.pri").click()
        await pg.locator(".tabs button", has_text=re.compile("网络|Network")).first.click()
        await pg.wait_for_timeout(2500)
        sw = pg.locator("h3", has_text=hot).locator("label.sw input")
        check("debug console: on the router link, hotspot switch off",
              (await pg.evaluate("vm.S.wifi.mode")) == "sta" and not (await sw.is_checked()),
              await pg.evaluate("vm.S.wifi.mode"))
        await sw.click()
        await pg.wait_for_selector(".modal-bg .modal", timeout=5000)
        body = (await pg.locator(".modal-bg .modal p").inner_text()).replace("\n", " ")
        check("debug console: the hotspot switch asks first and says this page drops",
              says_page_drops(body), body[:100])
        await pg.locator(".modal-bg .modal .row button").nth(1).click()
        try:
            await pg.wait_for_function("vm.S.wifi.mode === 'ap' && !!vm.S.wifi.ssid", timeout=30000)
            got = (await pg.evaluate("vm.S.wifi.ssid"), await pg.evaluate("vm.S.wifi.mode"))
        except Exception as exc:
            got = str(exc)[:80]
        check("debug console: switched to the hotspot, the page shows its name", got[1] == "ap" if isinstance(got, tuple) else False, got)
        # ── debug console: on the hotspot, join the network ──
        # not awaited: the handler asks first and returns only after the answer
        await pg.evaluate("() => { vm.wifiConnect(%s, ''); }" % json.dumps(open_ssid))
        await pg.wait_for_selector(".modal-bg .modal", timeout=5000)
        body = (await pg.locator(".modal-bg .modal p").inner_text()).replace("\n", " ")
        check("debug console: joining from the hotspot asks first (the hotspot closes)",
              "热点" in body or "hotspot" in body, body[:100])
        await pg.locator(".modal-bg .modal .row button").nth(1).click()
        ok, st, secs = await asyncio.get_running_loop().run_in_executor(None, wait_mode, api, "sta", 45, open_ssid)
        check("debug console: the join took the hotspot down and connected", ok, "%s %.0fs" % (st.get("mode"), secs))
        check("debug console: no page errors", not errs, errs[:3])
        await ctx.close()

        # ── user console: on the router link, switch to the hotspot ──
        ctx = await b.new_context(viewport={"width": 1280, "height": 900})
        pg = await ctx.new_page()
        errs = []
        pg.on("pageerror", lambda e: errs.append("pageerror: " + str(e)[:160]))
        pg.on("console", lambda m: errs.append("console: " + m.text[:160]) if m.type == "error" else None)
        await pg.goto(u + "/", timeout=30000)
        await pg.wait_for_timeout(2500)
        if await pg.locator("input[autocomplete=username]").count():
            await pg.locator("input[autocomplete=username]").fill(user)
            await pg.locator("input[autocomplete=current-password]").fill(pw)
            await pg.locator("button.primary[type=submit]").click()
            await pg.wait_for_timeout(4000)
        await pg.goto(u + "/#/device/wifi", timeout=30000)
        await pg.wait_for_timeout(2500)
        tab = pg.locator("button[aria-pressed]", has_text=re.compile("AP 热点|AP hotspot|Hotspot")).first
        await tab.click()
        await pg.wait_for_timeout(800)
        errs.clear()          # the login page's own unauthenticated probe is not the switch's
        await pg.locator("section button.primary", has_text=re.compile("连接|Connect")).first.click()
        await pg.wait_for_selector(".add-dialog", timeout=5000)
        body = (await pg.locator(".add-dialog").inner_text()).replace("\n", " ")
        check("user console: the hotspot button asks first and says this page drops",
              says_page_drops(body), body[:100])
        await pg.locator(".add-dialog .confirm-actions button").nth(1).click()
        ok, st, secs = await asyncio.get_running_loop().run_in_executor(None, wait_mode, api, "ap", 25)
        check("user console: switched to the hotspot", ok and bool(st.get("ssid")), "%s %.0fs" % (st.get("mode"), secs))
        try:
            await pg.wait_for_function("document.body.innerText.includes('reGoggles-')", timeout=15000)
            shown = True
        except Exception:
            shown = False
        check("user console: the page shows the hotspot", shown)
        check("user console: no page errors", not errs, errs[:3])
        await b.close()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="192.168.9.1")
    ap.add_argument("--open-ssid", default="", help="an open network in range (puts the unit on a real router link)")
    a = ap.parse_args()
    pw = os.environ.get("RG_PW")
    if not pw:
        print("RG_PW (root password) required", file=sys.stderr)
        return 2
    api = Api(a.host, pw)
    open_ssid = a.open_ssid

    print("== 1. API: one call each way ==")
    st0 = api.status()
    if st0.get("mode") != "ap":
        st, r = api.call("regoggles.network.wifi", "wifi.ap.start", {"band": "2g"})
        check("wifi.ap.start (to start from the hotspot)", st == 200 and r.get("async") is True, (st, r))
        wait_mode(api, "ap", 20)
    if open_ssid:
        st, r = api.call("regoggles.network.wifi", "wifi.sta.connect", {"ssid": open_ssid, "secure": "open"})
    else:
        st, r = api.call("regoggles.network.wifi", "wifi.sta.connect", {"ssid": BOGUS, "psk": "dollar-skip"})
    check("wifi.sta.connect while the hotspot runs → accepted in one call",
          st == 200 and r.get("accepted") is True, (st, r))
    if open_ssid:
        t0 = time.time()
        ok, st, secs = wait_mode(api, "sta", 45, open_ssid)
        while ok and not st.get("ip") and time.time() - t0 < 45:   # the address follows
            time.sleep(0.5)
            st = api.status()
        secs = time.time() - t0
        check("joined the open network from the hotspot (address included)", ok and bool(st.get("ip")),
              "%s %.0fs ip=%s" % (st.get("mode"), secs, st.get("ip")))
    else:
        ok, st, secs = wait_mode(api, "sta", 15, leave="ap")
        check("the hotspot gave way to the join", ok, "%s %.0fs" % (st.get("mode"), secs))
    ev = Events(api, "wifi.disconnected")
    time.sleep(0.5)
    st, r = api.call("regoggles.network.wifi", "wifi.ap.start", {"band": "2g"})
    check("wifi.ap.start from the station → accepted in one call", st == 200 and r.get("async") is True, (st, r))
    time.sleep(2)
    names = [e for _, e, _ in ev.drain()]
    ev.close()
    check("wifi.disconnected follows the switch to the hotspot", "wifi.disconnected" in names, names)
    ok, st, secs = wait_mode(api, "ap", 20)
    check("hotspot up after the switch", ok and bool(st.get("ssid")), "%s %.0fs" % (st.get("mode"), secs))

    print("== 2 + 3. consoles ==")
    if open_ssid:
        st = api.status()
        if not (st.get("mode") == "sta" and st.get("ssid") == open_ssid):
            api.call("regoggles.network.wifi", "wifi.sta.connect", {"ssid": open_ssid})
        ok, st, secs = wait_mode(api, "sta", 45, open_ssid)
        check("back on the router link for the console steps", ok, "%s %.0fs" % (st.get("mode"), secs))
        asyncio.run(consoles(api, "http://%s" % a.host, "root", pw, open_ssid))
    else:
        skip("console steps", "no --open-ssid: the router link is needed for the prompts")

    print("== 4. as found ==")
    if open_ssid:
        api.call("regoggles.network.wifi", "wifi.sta.forget", {"ssid": open_ssid})
        st, r = api.call("regoggles.network.wifi", "wifi.sta.list")
        nets = r.get("networks") if isinstance(r, dict) else None
        check("the network joined for the test is forgotten", isinstance(nets, list) and not nets, nets)
    st = api.status()
    if st0.get("mode") == "sta":
        if not (st.get("mode") == "sta" and st.get("ip")):
            api.call("regoggles.network.wifi", "wifi.sta.restore")
        ok, st, secs = wait_mode(api, "sta", 45)
    else:       # found on the hotspot, or idle: the hotspot is the product default
        if st.get("mode") != "ap":
            api.call("regoggles.network.wifi", "wifi.ap.start", {"band": "2g"})
        ok, st, secs = wait_mode(api, "ap", 20)
    check("unit left in the mode it was found in", ok, "%s %.0fs" % (st.get("mode"), secs))

    failed = [n for n, ok, _ in RESULTS if not ok]
    print("\n==== %d checks, %d passed, %d failed ====" % (len(RESULTS), len(RESULTS) - len(failed), len(failed)))
    for n in failed:
        print("   FAIL", n)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
