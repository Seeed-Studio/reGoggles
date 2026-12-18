#!/usr/bin/env python3
"""console-verfix-check.py — the console's "use the image's version" on the
glasses, real Chromium.

    RG_PW=<root password> python3 console-verfix-check.py --host 192.168.9.1 [--no-reboot]

The board must be inconsistent first (a hot-deployed daemon is enough: it
publishes another build than the image). Flow: the version card offers the
button and lists exactly the inconsistent items; the button ticks them; the
confirm replaces the overlay's copies and the glasses restart; back online the
verdict is consistent and the overlay no longer holds the file. --no-reboot
stops before the confirm (nothing is changed on the board).
Exit code 0 iff every check passed.
"""
import argparse
import asyncio
import json
import os
import sys
import time
from playwright.async_api import async_playwright

RESULTS = []


def check(name, ok, detail=""):
    RESULTS.append((name, bool(ok)))
    print("%s %-64s %s" % ("PASS" if ok else "FAIL", name, str(detail)[:150]), flush=True)


async def wait_until(pg, expr, timeout_s, step=1.0):
    t0 = time.time()
    while time.time() - t0 < timeout_s:
        try:
            if await pg.evaluate("()=>!!(%s)" % expr):
                return True, time.time() - t0
        except Exception:
            pass
        await pg.wait_for_timeout(int(step * 1000))
    return False, time.time() - t0


async def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="192.168.9.1")
    ap.add_argument("--user", default="root")
    ap.add_argument("--password", default=os.environ.get("RG_PW", ""))
    ap.add_argument("--no-reboot", action="store_true")
    a = ap.parse_args()
    if not a.password:
        print("RG_PW (glasses root password) not set", file=sys.stderr)
        return 2
    base = "http://%s/debug" % a.host
    async with async_playwright() as p:
        b = await p.chromium.launch()
        ctx = await b.new_context(viewport={"width": 1280, "height": 900})
        pg = await ctx.new_page()
        errs = []
        pg.on("pageerror", lambda e: errs.append(str(e)[:200]))
        await pg.goto(base, timeout=20000)
        await pg.wait_for_timeout(1500)
        vis = pg.locator("#login input:visible")
        await vis.nth(0).fill(a.user)
        await vis.nth(1).fill(a.password)
        await pg.locator("#login button.pri").click()
        await pg.wait_for_timeout(3000)
        await pg.locator(".tabs button", has_text="系统").click()
        ok, dt = await wait_until(pg, "vm.S.ver.data && vm.S.ver.data.consistent === false", 20, 0.5)
        probs = await pg.evaluate("()=>JSON.stringify((vm.S.ver.data||{}).problems||[])")
        check("the board is inconsistent to begin with", ok, probs[:120])
        if not ok:
            await b.close()
            return 1
        bad = await pg.evaluate("()=>JSON.stringify(vm.verBad)")
        btn = pg.locator(".tabpane:visible button.btn", has_text="切回固件版本")
        check("the version card offers the button", await btn.count() == 1)
        await btn.click()
        await pg.wait_for_timeout(500)
        n = await pg.evaluate("()=>Object.keys(vm.S.ver.fix||{}).length")
        check("every inconsistent item is listed and ticked", n == len(json.loads(bad)) and n > 0, "%d items %s" % (n, bad[:90]))
        names = await pg.evaluate("()=>JSON.stringify(vm.verFixNames)")
        check("the selection names them", names == json.dumps([x["name"] for x in json.loads(bad)]), names)
        if a.no_reboot:
            check("stopped before the confirm (--no-reboot)", True)
            await b.close()
            failed = [k for k, v in RESULTS if not v]
            print("\n=== %d checks, %d passed, %d failed ===" % (len(RESULTS), len(RESULTS) - len(failed), len(failed)))
            return 1 if failed else 0
        await pg.locator(".tabpane:visible button.btn.pri", has_text="替换所选并重启").click()
        ok, dt = await wait_until(pg, "vm.S.offline === true", 40, 0.5)
        check("the glasses restart", ok, "%.0f s" % dt)
        ok, dt = await wait_until(pg, "vm.S.entered === true && vm.S.offline === false && vm.S.dev.uptime > 0 && vm.S.dev.uptime < 240"
                                         " && vm.S.ver.data && vm.S.ver.data.consistent === true", 240, 2)
        state = await pg.evaluate("()=>JSON.stringify({entered: vm.S.entered, offline: vm.S.offline, tab: vm.S.tab, uptime: vm.S.dev.uptime, consistent: (vm.S.ver.data || {}).consistent})")
        check("back online with a consistent version list", ok, "%.0f s, state %s" % (dt, state))
        if ok:
            probs = await pg.evaluate("()=>JSON.stringify(vm.S.ver.data.problems||[])")
            check("no problem left", probs == "[]", probs[:100])
            check("the button is gone again", await pg.locator(".tabpane:visible button.btn", has_text="切回固件版本").count() == 0)
        check("zero JS errors", not errs, errs[:2])
        await b.close()
    failed = [k for k, v in RESULTS if not v]
    print("\n=== %d checks, %d passed, %d failed ===" % (len(RESULTS), len(RESULTS) - len(failed), len(failed)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
