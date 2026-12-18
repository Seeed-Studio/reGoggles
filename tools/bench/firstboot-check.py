#!/usr/bin/env python3
"""firstboot-check — the first-boot password gate in the console, real Chromium.

    RG_PW=<root password> python3 firstboot-check.py --host 192.168.9.1 [--url http://192.168.9.1/]

The board must run the new sysd/gateway/console (the marker file
/mnt/UDISK/.password-set decides the state). Flow:
  1. (API) auth.password.restore → the gate closes: marker gone
  2. not logged in → the login card, nothing of the app
  3. login with the current password → the first-boot card (no app)
  4. a 5-char or mismatched new password is refused
  5. set → the page logs in again by itself and the app opens
  6. (API) the marker exists; auth.check reports must_change_password as false
The password ends as it began (set back to RG_PW in step 5).
"""
from __future__ import annotations

import argparse
import asyncio
import json
import os
import sys
import urllib.request

RESULTS: list[tuple[str, bool, str]] = []
DEFAULT_PW = "regoggles"     # the image's factory password (docs/api/objects/auth.md)


def check(name: str, ok: bool, detail="") -> bool:
    RESULTS.append((name, bool(ok), str(detail)[:120]))
    print("%s %-64s %s" % ("PASS" if ok else "FAIL", name, str(detail)[:120] if not ok else ""), flush=True)
    return bool(ok)


def api(base: str, obj: str, meth: str, args=None, tok=None):
    h = {"Content-Type": "application/json"}
    if tok:
        h["Authorization"] = "Bearer " + tok
    req = urllib.request.Request(base + "/v1/call", data=json.dumps(
        {"object": obj, "method": meth, "args": args or {}}).encode(), headers=h)
    try:
        with urllib.request.urlopen(req, timeout=20) as r:
            return r.status, json.loads(r.read())
    except urllib.error.HTTPError as e:
        return e.code, json.loads(e.read() or b"{}")


async def run(a, pw: str) -> int:
    from playwright.async_api import async_playwright

    st, r = api(a.base, "regoggles.auth", "auth.login", {"user": "root", "password": pw})
    tok = (r.get("result") or {}).get("token", "")
    if not tok:      # the gate is closed on this board already: the default password is in force
        st, r = api(a.base, "regoggles.auth", "auth.login", {"user": "root", "password": DEFAULT_PW})
        tok = (r.get("result") or {}).get("token", "")
        api(a.base, "regoggles.auth", "auth.password.set", {"user": "root", "old": DEFAULT_PW, "new": pw}, tok=tok)
    check("login (API) for the setup", st == 200 and bool(tok), (st, r))
    st, r = api(a.base, "regoggles.auth", "auth.password.restore", {}, tok=tok)
    check("setup: auth.password.restore closes the gate", st == 200 and r["result"].get("must_change_password") is True, (st, r))

    async with async_playwright() as p:
        browser = await p.chromium.launch(args=["--autoplay-policy=no-user-gesture-required"])
        ctx = await browser.new_context(viewport={"width": 1280, "height": 860}, locale="zh-CN")
        pg = await ctx.new_page()
        errs: list[str] = []
        pg.on("pageerror", lambda e: errs.append(str(e)))
        await pg.goto(a.url, wait_until="domcontentloaded")
        await pg.wait_for_selector("#login:visible", timeout=15000)
        check("not logged in: the login card, no app", await pg.locator("#login:visible").count() == 1 and await pg.locator("nav.tabs:visible").count() == 0)
        await pg.screenshot(path=os.path.join(a.shots, "fb-00-login.png"))

        ins = pg.locator("#login input:visible")
        n = await ins.count()
        # device-served page: [user, password]; off-device: [host, user, password]
        if n >= 3:
            await ins.nth(0).fill(a.host)
        await ins.nth(n - 2).fill("root")
        await ins.nth(n - 1).fill(DEFAULT_PW)      # the gate is closed: only the default logs in
        await pg.locator("#login button.pri:visible").click()
        await pg.wait_for_selector("#login input[autocomplete=current-password]", timeout=15000)
        card = await pg.locator("#login").text_content()
        check("login → the first-boot card (no app)", await pg.locator("nav.tabs:visible").count() == 0 and "出厂密码" in card, card[:80])
        await pg.screenshot(path=os.path.join(a.shots, "fb-01-firstboot.png"))

        ins = pg.locator("#login input:visible")     # [old, new, repeat]
        await ins.nth(0).fill(DEFAULT_PW)
        await ins.nth(1).fill("short")
        check("set button disabled under 6 chars", await pg.locator("#login button.pri:visible").is_disabled())
        check("only the first-boot form is on the card (no second .pri button)", await pg.locator("#login button.pri:visible").count() == 1)
        await ins.nth(1).fill("newpass-concrete-1")
        await ins.nth(2).fill("newpass-concrete-2")
        await pg.locator("#login button.pri:visible").click()
        await pg.wait_for_timeout(600)
        check("mismatched repeat refused, stays on the card", await pg.locator("nav.tabs:visible").count() == 0 and "不一样" in (await pg.locator("#login").text_content()))
        await ins.nth(1).fill(pw)
        await ins.nth(2).fill(pw)
        await pg.locator("#login button.pri:visible").click()
        await pg.wait_for_timeout(5000)
        await pg.wait_for_selector("nav.tabs:visible", timeout=15000)
        check("set → logs in by itself → the app opens", await pg.locator("nav.tabs:visible").count() == 1 and await pg.locator("#login:visible").count() == 0)
        await pg.screenshot(path=os.path.join(a.shots, "fb-02-after.png"))
        check("zero page errors", not errs, errs[:2])
        await ctx.close()
        await browser.close()

    st, r = api(a.base, "regoggles.auth", "auth.login", {"user": "root", "password": pw})
    tok = (r.get("result") or {}).get("token", "")
    check("after: must_change_password false, the API is open",
          st == 200 and r["result"].get("must_change_password") is False
          and api(a.base, "regoggles.camera", "camera.list", tok=tok)[0] == 200, (st, r))
    failed = [n for n, ok, _ in RESULTS if not ok]
    print("\n==== %d checks, %d passed, %d failed ====" % (len(RESULTS), len(RESULTS) - len(failed), len(failed)))
    return 1 if failed else 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="192.168.9.1")
    ap.add_argument("--url", default="")
    ap.add_argument("--shots", default="/tmp/fb-shots")
    a = ap.parse_args()
    a.base = "http://" + a.host
    a.url = a.url or a.base + "/"
    pw = os.environ.get("RG_PW", "")
    if not pw:
        print("RG_PW (root password) required", file=sys.stderr)
        return 2
    os.makedirs(a.shots, exist_ok=True)
    return asyncio.run(run(a, pw))


if __name__ == "__main__":
    sys.exit(main())
