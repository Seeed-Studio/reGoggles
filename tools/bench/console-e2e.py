#!/usr/bin/env python3
"""Console full-coverage E2E — drives the reGoggles web console in a real
Chromium against the real glasses and exercises every control.

Runs on a host that can reach the glasses over HTTP and, for device-side
truth, has them on adb (the jump host). Playwright + chromium required
(a Python env with Playwright on the jump host).

  python3 console-e2e.py --host 192.168.9.1 [--password …] [--mobile]
                         [--adb SERIAL] [--no-reboot]

Coverage (each item asserts a VISIBLE outcome, not just an API code):
  login → 10 tabs render → per tab every control
  overview: gauges populated and drawing, health chip, peripherals, uptime;
            firmware-update bar (a chip differs from the image's firmware):
            shown on every page, upgrade → confirmation (cancelled here),
            ignore → until the next login; the positive case is a routed
            answer, so no firmware is touched
  camera:   stream start/stop per present cam (RTSP + preview), preview
            decodes real frames; the capture bar composes a session
            (video + audio + IMU) → live badge, ticking timer, data types
            → stop → saved toast, and the streams are still running after
  files:    the session list shows it with one badge per data type, file
            lines carry their kinds, select → "export selected" (ids=),
            download a segment (size > 0), export zip (members valid)
  sensors:  IMU read (6 axes non-dash), DEN/int knob toggles and restores
  audio:    an audio-only capture session: start → status (audio.state
            events) → stop → listed with its track → the WAV plays in the page
            and on the glasses; music library: upload through the page, play
            on the glasses, stop, delete
  network:  wifi status, scan lists the current SSID, radio off →
            console shows the offline banner → the glasses restore the
            radio by themselves → console reconnects; kept off →
            restored from outside (adb, as Bluetooth would) → reconnect;
            bluetooth pairing window opened/closed from the page (device
            truth over adb), forget-all modal opens and is cancelled
  system:   version card (consistency verdict tag, image line, package
            table, kernel modules, the export downloads the text report),
            time sync (device clock == host clock), LED toggle (device
            state flips), SSH toggle (restored), OTA list, reboot modal
            cancel, then a REAL reboot: console signs back in by itself
  system:   factory-reset modal opens and cancels (the real erase is an
            adb test), wrong current password is refused with a reason
  dev:      events table fills, device logs + tail + bundle link, ubus
            runner returns JSON, filter works
  both viewports: 1280 and 390 (mobile tab bar), zero JS errors.

Device-side truth (radio really off, really back, uptime after reboot)
comes from adb; without --adb those checks are reported as SKIP.
Exit code: 0 iff no check failed.
"""
import argparse
import asyncio
import io
import json
import math
import os
import re
import struct
import subprocess
import sys
import time
import traceback
import wave
import zipfile

from playwright.async_api import async_playwright

RESULTS = []
ADB = ""
SKIPS = 0


def check(name, ok, detail=""):
    RESULTS.append((name, bool(ok), str(detail)[:120]))
    print("%s %-56s %s" % ("PASS" if ok else "FAIL", name, str(detail)[:120]), flush=True)


def skip(name, why):
    global SKIPS
    SKIPS += 1
    print("SKIP %-56s %s" % (name, why), flush=True)


XFAILS = 0


def xfail(name, ok, issue, detail=""):
    """A check that is a recorded known issue:
    failing is expected and not counted; passing means the issue is gone."""
    global XFAILS
    if ok:
        print("PASS %-56s %s  (%s no longer reproduces)" % (name, str(detail)[:90], issue), flush=True)
        RESULTS.append((name, True, str(detail)[:120]))
        return
    XFAILS += 1
    print("XFAIL %-56s %s  [known %s]" % (name, str(detail)[:90], issue), flush=True)


def dev(cmd, timeout=30):
    """adb shell on the glasses (device-side truth). '' without --adb."""
    if not ADB:
        return None
    p = subprocess.run(["adb", "-s", ADB, "shell", cmd], capture_output=True,
                       text=True, timeout=timeout)
    return (p.stdout or "").replace("\r", "")


def dev_truth(name, cmd, expect, absent=""):
    """PASS when every regex in `expect` matches the adb output."""
    out = dev(cmd)
    if out is None:
        skip(name, "no --adb")
        return
    miss = [e for e in expect if not re.search(e, out, re.M)]
    check(name, not miss, ("missing " + ", ".join(miss)) if miss else out.strip().replace("\n", " ")[:110])


async def wait_until(pg, expr, timeout_s, step=1.0):
    t0 = time.time()
    while time.time() - t0 < timeout_s:
        try:
            if await pg.evaluate("()=>(" + expr + ")"):
                return True, int(time.time() - t0)
        except Exception:
            pass          # page mid-navigation or device away: keep waiting
        await pg.wait_for_timeout(step * 1000)
    return False, int(time.time() - t0)


async def api_eval(pg, obj, method, args=None, tries=3):
    """POST /v1/call from the page; retries transient failures (the page
    fires a burst of requests right after a reconnect)."""
    for k in range(tries):
        v = await pg.evaluate(api_js(obj, method, args))
        if v is not None:
            return v
        if k + 1 < tries:
            await pg.wait_for_timeout(1000)
    return None


def api_js(obj, method, args=None):
    return ("()=>fetch('/v1/call',{method:'POST',headers:{Authorization:'Bearer '+vm.S.tok,"
            "'Content-Type':'application/json'},body:JSON.stringify({object:'regoggles.%s',"
            "method:'%s',args:%s})}).then(r=>r.json()).then(j=>j.result)" % (obj, method, json.dumps(args or {})))


async def desktop_pass(a, browser, base):
    ctx = await browser.new_context(viewport={"width": 1280, "height": 900},
                                    accept_downloads=True)
    pg = await ctx.new_page()
    errs, cons = [], []
    pg.on("pageerror", lambda e: errs.append(str(e)[:200]))
    pg.on("console", lambda m: cons.append(m.text[:200]) if m.type == "error" else None)
    await pg.goto(base, timeout=20000)
    await pg.wait_for_timeout(1200)

    async def shot(name):
        await pg.screenshot(path=f"{a.shots}/{name}.png", full_page=True)

    async def tab(name):
        await pg.locator(".tabs button", has_text=name).click()
        await pg.wait_for_timeout(900)
        # right after a radio cycle the page may still be resyncing: wait
        # for a stable link before asserting anything
        await wait_until(pg, "!vm.S.offline", 20, 0.5)

    def vm(expr):
        return pg.evaluate(f"()=>{expr}")

    def real_errors():
        """Console errors that mean something: not the resource noise of a
        radio cycle, and not the wrong-old-password refusal the system tab
        test asks for on purpose (the page logs every E_* answer)."""
        skip = ("404", "Failed to load resource", "net::ERR", "auth.auth.password.set",
                "discovery.discovery.list {error: E_STATE")   # a reload inside the 3 s browse
        return [c for c in cons if not any(k in c for k in skip)]

    async def stop_here(section):
        """--until: the JS-error checks still run, then the pass ends."""
        if a.until and a.until == section:
            real_cons = real_errors()
            check("zero JS errors (desktop)", not errs, errs[:3])
            check("zero console errors (desktop)", not real_cons, real_cons[:3])
            await ctx.close()
            return True
        return False

    # login
    check("login card renders", await pg.locator("#login").count() == 1)
    vis = pg.locator("#login input:visible")
    check("login hides host box (served by device)", await vis.count() == 2, await vis.count())
    await shot("00-login")
    await vis.nth(0).fill(a.user)
    await vis.nth(1).fill(a.password)
    await pg.locator("#login button.pri").click()
    await pg.wait_for_timeout(3000)
    check("login → console", await pg.locator(".tabs button").count() == 10)
    # clean slate: stop any stream / recording left by an earlier run
    await pg.evaluate("""async()=>{const h={Authorization:'Bearer '+vm.S.tok};
        await fetch('/v1/call',{method:'POST',headers:{...h,'Content-Type':'application/json'},body:JSON.stringify({object:'regoggles.capture',method:'capture.stop',args:{}})}).catch(()=>{});
        await fetch('/v1/call',{method:'POST',headers:{...h,'Content-Type':'application/json'},body:JSON.stringify({object:'regoggles.camera',method:'camera.stream.stop',args:{cam:-1}})}).catch(()=>{});
        await fetch('/v1/call',{method:'POST',headers:{...h,'Content-Type':'application/json'},body:JSON.stringify({object:'regoggles.audio',method:'audio.record.stop',args:{}})}).catch(()=>{});
        await fetch('/v1/call',{method:'POST',headers:{...h,'Content-Type':'application/json'},body:JSON.stringify({object:'regoggles.network.wifi',method:'wifi.radio',args:{on:true}})}).catch(()=>{});
        await new Promise(r=>setTimeout(r,5000));}""")
    check("header shows device pill", "reGoggles" in (await pg.locator("header .pill").first.text_content()))
    check("transport pill IP", (await pg.locator("header .pill.gray").text_content()).strip() == "IP")
    check("console online (no offline banner)", await pg.locator(".offbar").count() == 0)
    present = await vm("vm.presentCams().map(c => c.id)")
    npres = len(present)
    check("cameras present on this unit", npres >= 1, present)

    # overview
    await tab("总览")
    await pg.wait_for_timeout(2500)
    cpu = await vm("vm.S.stats.cpu")
    check("overview: cpu gauge populated", cpu is not None and cpu >= 0, f"cpu={cpu}")
    check("overview: peripherals listed", await pg.locator(".pitem").count() >= 4, await pg.locator(".pitem").count())
    check("overview: on peripherals green", await pg.locator(".pitem.on").count() >= 3, await pg.locator(".pitem.on").count())
    uptime = await vm("vm.S.dev.uptime")
    check("overview: uptime shown", uptime > 0, uptime)
    drift = await pg.evaluate("()=>Math.abs(vm.S.dev.epoch - Date.now())")
    check("overview: device clock within 2 min of this host", drift < 120000, f"{drift / 1000:.0f} s")
    chip = (await pg.locator(".tabpane:visible h3 .tag").first.text_content()).strip()
    check("overview: health chip reads 正常 while nothing is wrong", chip == "正常", chip)
    check("overview: no health banner while ok", await pg.locator(".hlbar").count() == 0)
    arcs = await pg.evaluate("()=>[...document.querySelectorAll('.gauge .vl')].map(p => getComputedStyle(p).strokeDashoffset)")
    check("overview: the three gauges draw an arc", len(arcs) == 3 and all(0 <= float(a.rstrip('px')) < 100 for a in arcs), arcs)
    await shot("01-overview")

    # firmware-update bar. The live device decides the real case; a unit that
    # really has a pending update is only asked to ignore (never to upgrade).
    async def relogin_page():
        await pg.evaluate("()=>localStorage.removeItem('rg_token')")
        await pg.reload()
        await pg.wait_for_selector("#login input:visible", timeout=15000)
        v = pg.locator("#login input:visible")
        await v.nth(0).fill(a.user)
        await v.nth(1).fill(a.password)
        await pg.locator("#login button.pri").click()

    bar = pg.locator(".fwbar")
    live = await vm("vm.fwUpdates()")
    if live:
        check("firmware bar: the unit's pending update is shown", await bar.count() == 1, live)
        await bar.locator("button", has_text="忽略").click()
        check("firmware bar: ignore hides it", await bar.count() == 0)
        await relogin_page()
        await wait_until(pg, "vm.S && vm.S.entered && vm.fwUpdates().length > 0", 20, 0.5)
        check("firmware bar: back after a new login", await bar.count() == 1)
        await tab("总览")
    else:
        check("firmware bar hidden while every firmware matches", await bar.count() == 0)

        async def fw_route(route):
            try:
                req = route.request
                body = {}
                try:
                    body = json.loads(req.post_data or "{}")
                except ValueError:
                    pass
                if body.get("method") in ("ota.py32.install", "ota.wq.install"):
                    # this block never reaches the firmware
                    await route.fulfill(status=200, content_type="application/json",
                                        body=json.dumps({"result": {"accepted": True, "install_id": 32767, "size": 1}}))
                    return
                resp = await route.fetch()
                if body.get("method") == "ota.py32.status":
                    j = await resp.json()
                    r = j.get("result") if isinstance(j, dict) else None
                    if isinstance(r, dict):
                        r.update({"present": True, "bootloader": True, "boot": False, "version": "0x51",
                                  "update_available": True,
                                  "bundled": {"version": "0x52", "build": "00000000",
                                              "path": "/firmware-bar-test-no-such-file.bin", "ok": True}})
                        await route.fulfill(response=resp, json=j)
                        return
                await route.fulfill(response=resp)
            except Exception as e:
                if "already handled" not in str(e):   # the page reloaded while a handler was in flight
                    raise

        await pg.route("**/v1/call", fw_route)
        try:
            await pg.evaluate("()=>vm.py32Refresh()")
            await pg.wait_for_timeout(800)
            txt = (await bar.text_content()) if await bar.count() else ""
            laid = await bar.evaluate("e=>{const s=getComputedStyle(e);return s.display!=='none'&&s.visibility!=='hidden'&&e.offsetHeight>0}") if await bar.count() else False
            check("firmware bar shown for a differing firmware", await bar.count() == 1 and laid, txt.strip()[:90])
            check("firmware bar names the chip and both versions", "相机模组桥固件" in txt and "0x51" in txt and "0x52" in txt)
            await shot("01b-firmware-bar")
            await bar.locator("button", has_text="升级").click()
            await pg.wait_for_timeout(500)
            modal = pg.locator(".modal")
            check("firmware bar: upgrade asks for confirmation first",
                  await modal.count() == 1 and "升级" in (await modal.text_content()))
            await modal.locator(".btn", has_text="取消").first.click()
            check("firmware bar: cancelling sends no install", await modal.count() == 0)
            await bar.locator("button", has_text="忽略").click()
            check("firmware bar: ignore hides it", await bar.count() == 0)
            await pg.evaluate("()=>vm.refreshAll()")
            await pg.wait_for_timeout(2000)
            check("firmware bar: ignore holds while the page stays open", await bar.count() == 0)
            await relogin_page()
            await wait_until(pg, "vm.S && vm.S.entered && vm.fwUpdates().length === 1", 20, 0.5)
            check("firmware bar: back after a new login", await bar.count() == 1)
        finally:
            await pg.unroute("**/v1/call", fw_route)
        await pg.evaluate("()=>vm.refreshAll()")
        await pg.wait_for_timeout(2000)
        check("firmware bar gone once the device really matches", await bar.count() == 0)
        await tab("总览")
    if await stop_here("overview"):
        return

    # camera: stream every present cam with preview, verify decode
    await tab("相机")
    check("camera: record bar present", await pg.locator(".rectbar").count() >= 1)
    check("camera: capture button present", await pg.locator("button.btn.rec", has_text="开始采集").count() == 1)
    check("camera: one card per present cam (absent ones are not shown)", await pg.locator(".pvwrap").count() == npres, await pg.locator(".pvwrap").count())
    await shot("02-camera-idle")
    cards = pg.locator(".card", has=pg.locator(".pvwrap"))
    # orientation: the select on the card is the sensor readout relative to the
    # normal mounting (camera.flip.set; applied at the next stream start)
    osel = cards.nth(0).locator("select", has_text="180°")
    n_osel = await osel.count()
    check("camera: orientation select on the card, normal by default",
          n_osel == 1 and await osel.input_value() == "0", await osel.input_value() if n_osel else None)
    if n_osel == 1:
        await osel.select_option("1")                      # mirror
        await pg.wait_for_timeout(800)
        st = await api_eval(pg, "camera", "camera.status")
        c0 = (st or {}).get("cams", [{}])[0]
        check("camera: orientation select → camera.flip.set (hflip)", c0.get("hflip") is True, c0)
        await osel.select_option("0")
        await pg.wait_for_timeout(800)
        st = await api_eval(pg, "camera", "camera.status")
        c0 = (st or {}).get("cams", [{}])[0]
        check("camera: back to normal (no hflip, no vflip)", c0.get("hflip") is False and c0.get("vflip") is False, c0)
    await cards.nth(0).locator("button.btn.pri", has_text="启动").click()
    await pg.wait_for_timeout(7000)
    tags = await pg.locator(".card h3 .tag").all_text_contents()
    check("camera: cam0 streaming tag", any("推流中" in t for t in tags), tags)
    if npres == 2:
        await cards.nth(1).locator("button.btn.pri", has_text="启动").click()
        await pg.wait_for_timeout(9000)
        cards = pg.locator(".card", has=pg.locator(".pvwrap"))
        tags = await pg.locator(".card h3 .tag").all_text_contents()
        check("camera: both cams streaming", sum("推流中" in t for t in tags) == 2, tags)
        urlbars = await pg.locator(".urlbar code").all_text_contents()
        check("camera: RTSP urls shown", len(urlbars) == 2 and all("rtsp://" in u for u in urlbars), urlbars)
    else:
        skip("camera: both cams streaming", f"only cams {present} present")
    # preview on cam0 → real video frames
    await pg.locator(".pvwrap").nth(0).click()
    await pg.wait_for_timeout(6000)
    fr = await pg.evaluate("()=>{const v=document.getElementById('pv0');return v&&v.videoWidth?(v.videoWidth+'x'+v.videoHeight+' t='+v.currentTime.toFixed(1)+' f='+(v.getVideoPlaybackQuality?v.getVideoPlaybackQuality().totalVideoFrames:0)):'no-video'}")
    check("camera: cam0 preview decodes", "x" in fr and "t=0.0" not in fr, fr)
    await shot("03-camera-streaming")

    # capture: the bar composes a session (video + audio + IMU by
    # default); started while streaming it takes the runtime path — no
    # pipeline restart, so the preview must simply keep running
    present = await vm("vm.presentCams().map(c => c.id)")
    npres = len(present)
    bar = pg.locator(".card.wide .rectbar").first
    n_imu = len(await vm("vm.capImus"))
    n_tof = 1 if await vm("vm.S.tof.present") else 0     # the ToF checkbox, when the module is there
    check("capture: bar offers cams, audio, every IMU and the ToF",
          await bar.locator("label.swlab").count() == npres + 1 + n_imu + n_tof,
          await bar.locator("label.swlab").all_text_contents())
    check("capture: audio mode + segment + duration selects", await bar.locator("select").count() == 3)
    check("capture: segment select offers no segments", "不分段" in (await bar.locator("select").nth(1).text_content()))
    # the primary action must be visible WITHOUT the pointer on it (a broken
    # color variable once left it white on white; only :hover showed it)
    await pg.mouse.move(2, 2)
    await pg.wait_for_timeout(200)
    recbg = await pg.evaluate("()=>getComputedStyle(document.querySelector('.tabpane:not([style*=\"display: none\"]) button.btn.rec')).backgroundColor")
    check("capture: start button is red without hover", recbg == "rgb(220, 38, 38)", recbg)
    t_click = time.time()
    await pg.locator("button.btn.rec", has_text="开始采集").click()
    # accepted-style: the reply (not the session) flips the bar; over Wi-Fi the
    # round trip is 100–400 ms, so wait for it instead of guessing 300 ms
    ok, dt = await wait_until(pg, "document.querySelector('.tabpane:not([style*=\"display: none\"]) button.btn.rec')?.textContent.includes('停止采集')", 6, 0.1)
    check("capture: accepted at once (stop button already there)", ok, "%.2f s after the click" % (time.time() - t_click))
    ok, dt = await wait_until(pg, "vm.S.cap.active && vm.S.cap.state === 'recording'", 25, 0.5)
    detail = f"{dt} s after the click"
    if not ok:   # what the page believes + its event link, for the failure record
        detail += " " + str(await vm("JSON.stringify({state: vm.S.cap.state, active: vm.S.cap.active, id: vm.S.cap.id, linked: vm.S.linked, evCount: vm.S.evCount, last: (vm.S.events||[]).slice(-4).map(e => e.n || e.name)})"))
    check("capture: session reaches recording", ok, detail)
    check("capture: console did not mistake it for a lost link", not await vm("vm.S.offline"))
    live = await pg.locator(".card.wide h3 .tag.live").first.text_content() if await pg.locator(".card.wide h3 .tag.live").count() else ""
    check("capture: live badge on the camera tab", "采集中" in live, live.strip())
    badge = await pg.evaluate("""()=>{const e=document.querySelector('.tabpane:not([style*="display: none"]) .card.wide h3 .tag.live');
        if(!e) return null; const r=e.getBoundingClientRect(); const c=getComputedStyle(e);
        return {bg:c.backgroundColor, w:r.width, h:r.height};}""")
    check("capture: live badge is a visible red pill", bool(badge) and badge["bg"] == "rgb(220, 38, 38)" and badge["w"] > 20 and badge["h"] > 10, str(badge))
    check("capture: header turns red", await pg.locator("header .pill.red").count() == 1)
    check("capture: tab shows rec dot", await pg.locator(".tabs .recdot").count() == 1)
    want_types = ["video%d" % i for i in present] + ["audio"] + ["imu%d" % m["id"] for m in await vm("vm.capImus")]
    got = await vm("vm.capTypes")
    check("capture: the card names the session's data", got == want_types, got)
    e1 = await vm("vm.capElapsed")
    await pg.wait_for_timeout(2500)
    e2 = await vm("vm.capElapsed")
    check("capture: elapsed time walks between events", e2 >= e1 + 2, (e1, e2))
    check("capture: preview never dropped (runtime path)",
          await vm("vm.S.cam.st[0].pvOn && vm.S.cam.st[0].pvState === 'connected'"))
    check("capture: stream card reads streaming during the session", "推流中" in " ".join(await pg.locator(".card h3 .tag").all_text_contents()))
    await shot("03b-capturing")
    await pg.wait_for_timeout(1500)
    await pg.locator("button.btn.rec", has_text="停止采集").click()
    ok, dt = await wait_until(pg, "!vm.S.cap.active && vm.S.cap.state === 'closed'", 30, 0.5)
    check("capture: session closes", ok, f"{dt} s after the click")
    check("capture: saved toast", "采集已保存" in (await pg.locator("#toast").text_content()))
    check("capture: live badge gone", await pg.locator(".card.wide h3 .tag.live").count() == 0)
    check("capture: streams still running after the session", "推流中" in " ".join(await pg.locator(".card h3 .tag").all_text_contents()))
    cap = await vm("JSON.stringify(vm.S.cap.tracks)")
    check("capture: final status carries every track", all(('"%s"' % k) in cap for k in want_types) and '"rows":' in cap, cap[:200])
    capid = await vm("vm.S.cap.id")

    # stop streams
    for i in range(npres):
        b = cards.nth(i).locator("button.btn.danger.sm", has_text="停止")
        if await b.count():
            await b.click()
            await pg.wait_for_timeout(3500)
    await pg.wait_for_timeout(2000)
    check("camera: all stopped", "推流中" not in " ".join(await pg.locator(".card h3 .tag").all_text_contents()))
    if await stop_here("camera"):
        return

    # files: sessions by type, expand, select, download, export
    await tab("文件")
    await pg.wait_for_timeout(1500)
    rows = await pg.locator(".tabpane:visible table tr").count()
    check("files: sessions listed", rows >= 2, rows)
    newest_row = pg.locator(".tabpane:visible table tr").nth(1)
    first = await newest_row.text_content()
    check("files: newest is the session we just captured", capid in first, first[:60])
    badges = [b.strip() for b in await newest_row.locator("td .tag").all_text_contents() if b.strip()]
    check("files: the row carries one badge per data type", len(badges) >= len(want_types), badges)
    check("files: no separate audio file table", await pg.locator(".card.wide h3", has_text="音频文件").count() == 0)
    check("files: export button on newest", await pg.locator(".tabpane a.btn.pri", has_text="导出").count() >= 1)
    await newest_row.locator("input[type=checkbox]").check()
    ok, _ = await wait_until(pg, "(()=>{const a=document.querySelector('.card.wide h3 a.btn.pri');return a && a.textContent.includes('导出所选') && a.href.includes('ids=' + vm.S.cap.id)})()", 5, 0.5)
    check("files: selecting a session offers 'export selected' with ids=", ok)
    await newest_row.locator("input[type=checkbox]").uncheck()
    await pg.wait_for_timeout(300)
    check("files: 'export selected' goes away when nothing is selected", await pg.locator(".card.wide h3 a.btn.pri").count() == 0)
    fl = pg.locator(".tabpane button.btn.xs", has_text="文件")
    if await fl.count():
        await fl.first.click()
        await pg.wait_for_timeout(500)
        kinds = [k.strip() for k in await pg.locator(".fileline .tag").all_text_contents()]
        check("files: file lines carry their kinds (video / imu / timing)", await pg.locator(".fileline").count() >= 1
              and "视频" in kinds and "IMU" in kinds and "时间戳" in kinds, kinds[:10])
    await shot("04-files")
    # single-file download via the UI link
    dl = pg.locator(".fileline", has=pg.locator(".nm", has_text=".mp4")).locator("a", has_text="↓").first
    if await dl.count():
        async with pg.expect_download(timeout=90000) as dw:
            await dl.click()
        d = await dw.value
        path = await d.path()
        sz = os.path.getsize(path)
        check("files: segment download > 100 KB", sz > 100_000, f"{d.suggested_filename} {sz} B")
        head = open(path, "rb").read(12)
        check("files: downloaded file is MP4 (ftyp)", head[4:8] == b"ftyp", head)
    else:
        skip("files: segment download", "no file line")
    # zip export of the session
    async with pg.expect_download(timeout=180000) as dw:
        await pg.locator(".tabpane a.btn.pri", has_text="导出").first.click()
    d = await dw.value
    path = await d.path()
    try:
        with zipfile.ZipFile(path) as z:
            names = z.namelist()
            check("files: export zip valid", z.testzip() is None, names)
            check("files: export has mp4s, audio.timing, IMU and the manifest",
                  any(n.endswith(".mp4") for n in names) and "session.json" in names
                  and "audio.timing" in names and any(n.endswith(".rgimu") for n in names), names)
    except Exception as e:
        check("files: export zip valid", False, repr(e)[:100])
    if await stop_here("files"):
        return

    # sensors: every card reads its own IMU, in g / dps (the cards are keyed
    # by the sensor id; an id-less card made every button hit the first one
    # and the page divided already-scaled values by 16384)
    await tab("传感器")
    titles = [t.strip() for t in await pg.locator(".tabpane:visible .card h3").all_text_contents()]
    check("sensors: card titles are named", bool(titles) and not any("undefined" in t for t in titles), titles)
    check("sensors: IMU cards", len(titles) >= 1, len(titles))

    async def axes(i):
        return await pg.locator(".tabpane:visible .card").nth(i).locator(".imu span").all_text_contents()

    async def magnitude(v):
        return sum(float(x) ** 2 for x in v[:3]) ** 0.5 if all(x != "—" for x in v[:3]) else 0.0

    await pg.locator(".tabpane:visible .card").nth(0).locator("button.btn.sm", has_text="读取").click()
    await pg.wait_for_timeout(1500)
    v0 = await axes(0)
    check("sensors: read fills 6 axes", sum(v != "—" for v in v0[:6]) == 6, v0[:6])
    m0 = await magnitude(v0)
    check("sensors: first IMU reads gravity (|a| ≈ 1 g)", 0.8 < m0 < 1.2, f"|a| {m0:.3f}")
    if len(titles) >= 2:
        await pg.locator(".tabpane:visible .card").nth(1).locator("button.btn.sm", has_text="读取").click()
        await pg.wait_for_timeout(1500)
        v1, v0b = await axes(1), await axes(0)
        m1 = await magnitude(v1)
        check("sensors: second IMU reads gravity (|a| ≈ 1 g)", 0.8 < m1 < 1.2, f"|a| {m1:.3f}")
        check("sensors: reading the second IMU leaves the first one's values alone", v0 == v0b, (v0, v0b))
        check("sensors: the two cards show different samples", v1 != v0b, (v0b[:3], v1[:3]))
    # live: both IMUs stream at once, each on its own lease, in the same
    # units as the read button
    live_btn = lambda i: pg.locator(".tabpane:visible .card").nth(i).locator("button.btn.sm", has_text="实时")
    stop_btn = lambda i: pg.locator(".tabpane:visible .card").nth(i).locator("button.btn.sm", has_text="停止")
    await live_btn(0).click()
    ok, _ = await wait_until(pg, "vm.S.imus[0].liveInfo !== ''", 10, 0.5)
    lv = await axes(0)
    check("sensors: live stream fills the first card", ok, lv[:6])
    ml = await magnitude(lv)
    check("sensors: live values are in g (|a| ≈ 1 g)", 0.8 < ml < 1.2, f"|a| {ml:.3f}")
    if len(titles) >= 2:
        await live_btn(1).click()
        ok, _ = await wait_until(pg, "vm.S.imus[1].liveInfo !== ''", 10, 0.5)
        lv1 = await axes(1)
        check("sensors: the second IMU streams while the first keeps streaming", ok, lv1[:6])
        ml1 = await magnitude(lv1)
        check("sensors: second live stream is in g (|a| ≈ 1 g)", 0.8 < ml1 < 1.2, f"|a| {ml1:.3f}")
        live = await pg.evaluate("()=>JSON.stringify(vm.S.live)")
        check("sensors: both cards marked live", live == '{"0":true,"1":true}', live)
        a0, a1 = await axes(0), await axes(1)
        await pg.wait_for_timeout(1200)
        b0, b1 = await axes(0), await axes(1)
        check("sensors: both live cards keep updating", a0 != b0 and a1 != b1, (a0[3:6], b0[3:6], a1[3:6], b1[3:6]))
        await stop_btn(0).click()            # stopping one leaves the other alone
        await pg.wait_for_timeout(1200)
        x1 = await axes(1)
        await pg.wait_for_timeout(1200)
        check("sensors: stopping the first live stream leaves the second running",
              x1 != await axes(1) and await pg.evaluate("()=>JSON.stringify(vm.S.live)") == '{"1":true}')
        await stop_btn(1).click()
    else:
        await stop_btn(0).click()
    await pg.wait_for_timeout(600)
    await shot("05-sensors")
    det = pg.locator(".tabpane:visible details.adv").first
    await det.locator("summary").click()
    await pg.wait_for_timeout(300)
    sw = det.locator(".sw input").first
    before = await sw.is_checked()
    await sw.click()
    await pg.wait_for_timeout(1500)
    after = await sw.is_checked()
    check("sensors: DEN knob toggles", after != before, f"{before}→{after}")
    await sw.click()
    await pg.wait_for_timeout(1500)
    check("sensors: DEN knob restored", (await sw.is_checked()) == before)

    # audio: a recording is a capture session with one audio track; the
    # status arrives by audio.state events (no polling on this tab)
    await tab("音频")
    await pg.wait_for_timeout(800)
    check("audio: status card populated", bool(await vm("vm.S.audio.status.engine")))
    check("audio: no upload card", await pg.locator(".tabpane:visible .card h3", has_text="上传").count() == 0)
    await pg.locator("button.btn.pri", has_text="开始录音").click()
    ok, _ = await wait_until(pg, "vm.S.audio.status.recording === true", 15, 0.5)
    check("audio: recording (status through audio.state)", ok)
    await pg.wait_for_timeout(2500)
    live = await pg.locator(".tabpane:visible .kv .tag.live").first.text_content() if await pg.locator(".tabpane:visible .kv .tag.live").count() else ""
    check("audio: seconds shown while recording", "s" in live, live.strip())
    await shot("06-audio")
    await pg.locator("button.btn.danger", has_text="停止采集").click()
    ok, _ = await wait_until(pg, "vm.S.audio.status.recording === false && !vm.S.cap.active", 20, 0.5)
    check("audio: session closed", ok)
    check("audio: the button disables again with no session", await pg.locator("button.btn.danger", has_text="停止采集").first.is_disabled())
    rows = await pg.locator(".tabpane:visible .card.wide table tr").count()
    check("audio: the session is listed with its track", rows >= 2, rows)
    # the sessions card only: the music library above it has 播放 buttons too
    sess = pg.locator(".tabpane:visible .card.wide", has_text="带音频的会话").locator("tr", has_text="WAV").first
    play = sess.locator("button.btn.xs", has_text=re.compile(r"^播放$"))
    if await play.count():
        await play.click()
        ok, _ = await wait_until(pg, "vm.S.audio.playing === true", 10, 0.5)
        check("audio: the session's WAV plays in the page", ok)
        tag = await pg.locator(".tabpane:visible .kv .tag.ok").first.text_content() if await pg.locator(".tabpane:visible .kv .tag.ok").count() else ""
        check("audio: now-playing tag names the file", "audio.wav" in tag, tag.strip())
        await pg.locator("button.btn", has_text="停止页面播放").click()
        await pg.wait_for_timeout(500)
        check("audio: page playback stops", not await vm("vm.S.audio.playing"))
    else:
        skip("audio: the session's WAV plays in the page", "no play button")

    # glasses playback of that session: the speaker is the companion chip's,
    # so the visible truth is the status row (眼镜放音) driven by audio.status
    gplay = sess.locator("button.btn.xs", has_text="在眼镜上播放")
    if await gplay.count():
        await gplay.click()
        ok, _ = await wait_until(pg, "vm.S.audio.dev.playing === true", 10, 0.5)
        check("audio: the session plays on the glasses (status row)", ok)
        check("audio: the row names audio.wav with the session id",
              await vm("vm.S.audio.dev.file === 'audio.wav' && vm.S.audio.dev.id.length > 0"),
              await vm("JSON.stringify(vm.S.audio.dev)"))
        await pg.wait_for_timeout(1200)
        check("audio: the position advances", await vm("vm.S.audio.dev.pos > 0.3"), await vm("vm.S.audio.dev.pos"))
        await pg.locator("button.btn", has_text="停止眼镜放音").click()
        ok, _ = await wait_until(pg, "vm.S.audio.dev.playing === false", 10, 0.5)
        check("audio: glasses playback stops from the page", ok)
        check("audio: the stop button disables again", await pg.locator("button.btn", has_text="停止眼镜放音").first.is_disabled())
    else:
        skip("audio: the session plays on the glasses (status row)", "no glasses-play button")

    # microphone selection, record gain and volume: the card on this tab.
    # Two of the three switches → the session records those two, the status
    # and the session row name them; a volume slider → the device agrees
    card = pg.locator(".tabpane:visible .card.wide", has_text="录音增益 · 音量")
    check("audio: the microphone / volume card is there", await card.count() == 1)
    check("audio: three microphone switches, a record-gain select", await card.locator("label.swlab").count() == 3
          and await card.locator("select").count() == 1)
    mid = card.locator("label.swlab", has_text="中间").locator("input")
    was_mid = await mid.is_checked()
    if was_mid:
        await mid.uncheck()
    await pg.locator("button.btn.pri", has_text="开始录音").click()
    ok, _ = await wait_until(pg, "vm.S.audio.status.recording === true", 15, 0.5)
    check("audio: a recording of two microphones starts", ok)
    await pg.wait_for_timeout(1800)
    sel = await vm("JSON.stringify(vm.S.audio.status.mic_selected)")
    check("audio: the status names the selected microphones", sel == "[0,1]", sel)
    check("audio: the status row shows them by name",
          "左 + 右" in (await pg.locator(".tabpane:visible .kv").first.text_content()))
    await pg.locator("button.btn.danger", has_text="停止采集").click()
    ok, _ = await wait_until(pg, "vm.S.audio.status.recording === false && !vm.S.cap.active", 20, 0.5)
    check("audio: the two-microphone session closed", ok)
    # this tab's card shows the list as last loaded: the files tab, or a refresh
    await pg.evaluate("vm.recRefresh()")
    await pg.wait_for_timeout(800)
    txt = (await sess.text_content()) if await sess.count() else ""
    check("audio: the session row names its microphones", "左 + 右" in txt and "中间" not in txt, txt[:90])
    if was_mid:
        await mid.check()
    sliders = card.locator("input[type=range]")
    check("audio: three volume sliders", await sliders.count() == 3)
    await sliders.nth(0).evaluate("e => { e.value = -24; e.dispatchEvent(new Event('change')) }")
    ok, _ = await wait_until(pg, "vm.S.audio.status.volume.music_db === -24", 8, 0.5)
    vol = await api_eval(pg, "audio", "audio.volume.get")
    check("audio: the music slider sets the volume (the device agrees)", ok and vol.get("music_db") == -24, vol)
    await card.locator("button", has_text="恢复默认").click()
    ok, _ = await wait_until(pg, "vm.S.audio.status.volume.music_db === -12", 8, 0.5)
    check("audio: back to the default volume", ok)

    # the music library: upload a tone through the page's picker, play it on the
    # glasses, delete it — everything through the UI
    name = "rg-e2e-tone-%d.wav" % int(time.time())
    buf = io.BytesIO()
    w = wave.open(buf, "wb"); w.setnchannels(1); w.setsampwidth(2); w.setframerate(44100)
    w.writeframes(b"".join(struct.pack("<h", int(8000 * math.sin(2 * math.pi * 880 * i / 44100)))
                           for i in range(44100 * 8)))
    w.close()
    await pg.locator(".tabpane:visible input[type=file]").set_input_files(
        {"name": name, "mimeType": "audio/wav", "buffer": buf.getvalue()})
    ok, _ = await wait_until(pg, "vm.S.audio.music.some(m => m.name === '%s')" % name, 30, 0.5)
    check("audio: the uploaded WAV is listed in the music library", ok, await vm("vm.S.audio.upMsg"))
    check("audio: its length reads 8 s",
          await vm("Math.abs((vm.S.audio.music.find(m => m.name === '%s') || {}).seconds - 8) < 0.1" % name),
          await vm("JSON.stringify(vm.S.audio.music.find(m => m.name === '%s'))" % name))
    row = pg.locator(".tabpane:visible tr", has_text=name)
    n_music = await vm("vm.S.audio.music.length")
    check("audio: the library header counts every file", ("%d 项" % n_music) in (await pg.locator(".tabpane:visible .card.wide h3", has_text="音乐库").text_content()),
          await pg.locator(".tabpane:visible .card.wide h3", has_text="音乐库").text_content())
    await row.locator("button.btn.xs", has_text="播放").click()
    ok, _ = await wait_until(pg, "vm.S.audio.dev.playing === true && vm.S.audio.dev.file === '%s'" % name, 10, 0.5)
    check("audio: the music file plays on the glasses", ok)
    check("audio: it is not tied to a session", await vm("vm.S.audio.dev.id === ''"))
    await pg.wait_for_timeout(1200)
    check("audio: the position advances (music)", await vm("vm.S.audio.dev.pos > 0.3"), await vm("vm.S.audio.dev.pos"))
    # pause holds the position, resume continues from there
    await pg.locator(".tabpane:visible button.btn", has_text="暂停").click()
    ok, _ = await wait_until(pg, "vm.S.audio.dev.paused === true", 10, 0.5)
    check("audio: pause shows as paused", ok)
    p1 = await vm("vm.S.audio.dev.pos")
    await pg.wait_for_timeout(1500)
    p2 = await vm("vm.S.audio.dev.pos")
    check("audio: the position holds while paused", abs(p2 - p1) < 0.15, (p1, p2))
    check("audio: the now-playing tag shows the pause mark", "⏸" in (await pg.locator(".tabpane:visible .kv .tag.ok").first.text_content()))
    check("audio: resume is the only enabled control", await pg.locator(".tabpane:visible button.btn", has_text="继续").is_enabled()
          and await pg.locator(".tabpane:visible button.btn", has_text="暂停").is_disabled())
    await shot("06c-audio-paused")
    await pg.locator(".tabpane:visible button.btn", has_text="继续").click()
    ok, _ = await wait_until(pg, "vm.S.audio.dev.paused === false", 10, 0.5)
    check("audio: resume clears the pause", ok)
    await pg.wait_for_timeout(1500)
    p3 = await vm("vm.S.audio.dev.pos")
    check("audio: the position continues from where it held", p3 > p1 + 0.5, (p1, p3))
    await pg.locator("button.btn", has_text="停止眼镜放音").click()
    ok, _ = await wait_until(pg, "vm.S.audio.dev.playing === false", 10, 0.5)
    check("audio: music playback stops from the page", ok)
    await shot("06b-audio-music")
    await row.locator("button.btn.xs.danger").click()
    check("audio: delete asks for confirmation", await pg.locator(".modal").count() == 1)
    await pg.locator(".modal .btn.danger", has_text="确定").click()
    ok, _ = await wait_until(pg, "!vm.S.audio.music.some(m => m.name === '%s')" % name, 10, 0.5)
    check("audio: the file is deleted from the library", ok)
    if await stop_here("audio"):
        return

    # network
    await tab("网络")
    await pg.wait_for_timeout(12000)   # scan runs on tab entry
    ssid = await vm("vm.S.wifi.ssid")
    check("network: status shows SSID", bool(ssid), ssid)
    check("network: radio switch on", (await vm("vm.S.wifi.radio")) is True)
    rows = await pg.locator(".tabpane:visible .card.wide table tr").count()
    check("network: scan results listed", rows >= 2, rows)
    body = await pg.locator(".tabpane:visible .card.wide").first.text_content()
    check("network: current SSID in scan list", ssid in body)
    check("network: saved networks card", "ASUS" in (await pg.locator(".tabpane:visible .card", has_text="已保存网络").text_content()))
    check("network: raw i18n keys nowhere on the tab", not re.search(r"\b(net|file|rec|cam|sys|bt)\.[a-z.]+\b", body), re.search(r"\b(net|file|rec|cam|sys|bt)\.[a-z.]+\b", body))
    await shot("07-network")

    # ── bluetooth pairing window (regoggles.bt): opened and closed from the
    #    page; forget-all only opens its modal — a test never wipes the pairings
    btc = pg.locator(".tabpane:visible .card", has_text="蓝牙配对")
    check("bluetooth: pairing card present", await btc.count() == 1)
    auto = await vm("vm.S.bt.auto")
    check("bluetooth: window state read", await vm("vm.S.bt.seen") is True, "auto=%s" % auto)
    was_open = await vm("vm.S.bt.open")
    await btc.locator("button.btn.pri", has_text="配对新设备").click()
    ok, dt = await wait_until(pg, "vm.S.bt.open === true && vm.S.bt.window_s === 120", 6)
    check("bluetooth: pairing window opens from the page (120 s)", ok, f"{dt} s")
    txt = await btc.text_content()
    check("bluetooth: card says accepting and counts down", "可配对" in txt and "还剩" in txt, txt.strip()[:80])
    dev_truth("bluetooth: device-side window really open (adb)",
              "cat /sys/bus/serial/drivers/wq7036/serial0-0/bt_pair_window", [r"open=1", r"window_s=120"])
    await shot("07b-bluetooth")
    if not was_open and not auto:
        await btc.locator("button.btn.sm", has_text="关闭窗口").click()
        ok, dt = await wait_until(pg, "vm.S.bt.open === false", 6)
        check("bluetooth: window closes from the page", ok, f"{dt} s")
        dev_truth("bluetooth: device-side window closed (adb)",
                  "cat /sys/bus/serial/drivers/wq7036/serial0-0/bt_pair_window", [r"open=0", r"auto=0"])
    else:
        skip("bluetooth: window closes from the page", "window was open before the test" if was_open else "no paired device: always open")
    if not auto:
        await btc.locator("button.btn.danger", has_text="忘记所有设备").click()
        await pg.wait_for_timeout(400)
        check("bluetooth: forget-all asks for confirmation (says what it does)",
              await pg.locator(".modal").count() == 1 and "忘记所有已配对" in (await pg.locator(".modal").text_content()))
        await pg.locator(".modal .btn", has_text="取消").first.click()
        await pg.wait_for_timeout(300)
        check("bluetooth: forget-all cancelled (pairings untouched)", await pg.locator(".modal").count() == 0)

    # ── radio off: this page rides on that Wi-Fi ───────────────
    rsw = pg.locator(".tabpane:visible .card.wide .sw input").first
    await rsw.click()
    await pg.wait_for_timeout(400)
    check("network: radio-off asks confirmation (modal)", await pg.locator(".modal").count() == 1)
    check("network: modal explains the auto-restore", "30" in (await pg.locator(".modal").text_content()))
    await pg.locator(".modal .btn.danger", has_text="确定").click()
    ok, dt = await wait_until(pg, "vm.S.offline === true", 12, 0.5)
    check("network: console shows the offline banner after radio off", ok, f"{dt} s")
    if ok:
        btxt = await pg.locator(".offbar").text_content()
        check("network: banner announces the auto-restore", "恢复" in btxt, btxt.strip()[:60])
        check("network: switch reads off", (await vm("vm.S.wifi.radio")) is False)
    dev_truth("network: device radio really off (adb)", "ubus call regoggles.network.wifi wifi.status | grep -oE '\"(mode|radio)\": [^,]*'; pidof wpa_supplicant",
              [r'"mode": "none"', r'"radio": false'])
    await shot("08-offline")
    # the glasses turn the radio back on by themselves: the device is the
    # clock here, the page must follow (never judge a recovery by page
    # state alone — it is stale until a request gets through)
    t1 = time.time()
    back = None
    if ADB:
        while time.time() - t1 < 75:
            o = dev("ubus call regoggles.network.wifi wifi.status | grep -oE '\"(mode|ssid)\": \"[^\"]*\"'")
            if o and '"mode": "sta"' in o and '"ssid": "%s"' % ssid in o:
                back = True
                break
            time.sleep(2)
        check("network: glasses restore the radio by themselves (adb)", bool(back), f"{time.time() - t1:.0f} s after off")
    else:
        skip("network: glasses restore the radio by themselves (adb)", "no --adb")
        await pg.wait_for_timeout(20000)
    ok, dt = await wait_until(pg, "vm.S.offline === false && !!vm.S.wifi.ssid && vm.S.wifi.radio === true", 45, 1.0)
    check("network: console reconnects by itself", ok, f"{dt} s after the radio returned")
    dev_truth("network: device radio back (adb)", "ubus call regoggles.network.wifi wifi.status | grep -oE '\"(mode|radio)\": [^,]*'; pidof wpa_supplicant | wc -l",
              [r'"mode": "sta"', r'"radio": true', r"^[1-9]"])
    check("network: switch back on after the restore", (await vm("vm.S.wifi.radio")) is True)
    check("network: console online again", await pg.locator(".offbar").count() == 0)
    check("network: status card back", ssid in (await pg.locator(".tabpane:visible .card.wide").first.text_content()))
    if back is False:
        # never leave the glasses off the network because of a test
        dev("ubus call regoggles.network.wifi wifi.radio '{\"on\":true}'")
        await pg.wait_for_timeout(8000)

    # ── kept off: only an out-of-band path can bring it back ────
    await pg.wait_for_timeout(3000)      # let the fresh link settle
    keep = pg.locator(".tabpane:visible button.btn.sm", has_text="保持关闭")
    if await keep.count() and ADB:
        await keep.click()
        await pg.wait_for_timeout(400)
        check("network: keep-off asks confirmation", await pg.locator(".modal").count() == 1)
        await pg.locator(".modal .btn.danger", has_text="确定").click()
        ok, dt = await wait_until(pg, "vm.S.offline === true && vm.S.wifiKeptOff === true", 15, 0.5)
        check("network: kept off → offline banner", ok, f"{dt} s")
        if ok:
            btxt = await pg.locator(".offbar").text_content()
            check("network: banner tells how to recover", "蓝牙" in btxt and "重启" in btxt, btxt.strip()[:60])
        truth = None
        for _ in range(8):          # the teardown lands 300 ms after the reply
            truth = dev("ubus call regoggles.network.wifi wifi.status | grep -oE '\"(mode|restore_in_s)\": [^,]*'")
            if truth and '"mode": "none"' in truth:
                break
            time.sleep(0.5)
        check("network: device stays off (adb)", bool(truth) and '"mode": "none"' in truth and '"restore_in_s": 0' in truth, (truth or "").strip())
        await pg.wait_for_timeout(5000)
        check("network: still off after 5 s (no timer armed)", (await vm("vm.S.offline")) is True and "none" in (dev("ubus call regoggles.network.wifi wifi.status | grep -oE '\"mode\": \"[a-z]*\"'") or ""), "")
        # what a Bluetooth remote (or a reboot) would do:
        dev("ubus call regoggles.network.wifi wifi.radio '{\"on\":true}'")
        ok, dt = await wait_until(pg, "vm.S.offline === false && !!vm.S.wifi.ssid", 75, 1.0)
        check("network: radio turned on from outside → console reconnects", ok, f"{dt} s")
        check("network: banner gone, keep-off hint cleared", await pg.locator(".offbar").count() == 0 and not (await vm("vm.S.wifiKeptOff")))
    else:
        skip("network: kept off + outside restore", "needs --adb to bring the radio back")

    # system
    await tab("系统")
    # version card (sys.versions): verdict tag, image line, package table, export
    okv, _ = await wait_until(pg, "vm.S.ver.data && vm.S.ver.data.services !== undefined", 10, 0.5)
    ver = await vm("vm.S.ver.data || {}")
    vcard = pg.locator(".tabpane:visible .card.wide").filter(
        has=pg.locator("h3 a[href*='/v1/system/report']")).first
    vtag = vcard.locator("h3 .tag").first
    vcls = (await vtag.get_attribute("class")) or ""
    check("system: version card shows the consistency verdict",
          okv and ("ok" in vcls) == bool(ver.get("consistent"))
          and ("bad" in vcls) == (ver.get("consistent") is False),
          f"tag={vcls} consistent={ver.get('consistent')} problems={ver.get('problems')}")
    vsub = await vcard.locator("h3 .sub").text_content()
    img = ver.get("image") or {}
    check("system: version card shows image version · build · commit",
          bool(img.get("version")) and img["version"] in vsub
          and img.get("build", "\0") in vsub and img.get("commit", "\0") in vsub, vsub)
    svc = ver.get("services") or []
    bad = await vcard.locator("table").first.locator(".tag.bad").count()
    check("system: version card lists every package with its match tag",
          len(svc) >= 8 and bad == sum(1 for s in svc if not s.get("match")),
          f"{len(svc)} rows, {bad} mismatching")
    vdet = vcard.locator("details").first
    nmods = await vm("(vm.S.ver.data.modules || []).length")
    if nmods:
        await vdet.locator("summary").click()
        await pg.wait_for_timeout(300)
    check("system: version card lists the kernel modules", nmods >= 8
          and await vdet.locator("table tr").count() == nmods, nmods)
    href = await vcard.locator("h3 a[href*='/v1/system/report']").get_attribute("href")
    rep = await pg.evaluate("()=>(async()=>{const r=await fetch(%r);return [r.status, r.headers.get('content-type'), (await r.text()).slice(0,600)]})()" % href)
    check("system: export system info downloads the text report",
          rep[0] == 200 and "text/plain" in (rep[1] or "") and "image: version" in rep[2]
          and "services (package version" in rep[2] and ("consistent: yes" in rep[2]) == bool(ver.get("consistent")),
          rep[:2] + [rep[2][:160]])
    await pg.locator("button.btn.pri.sm", has_text="同步为本机时间").click()
    await pg.wait_for_timeout(3000)
    # the button writes the BROWSER's clock. A clock sample is only as
    # good as its read latency (right after a radio cycle the glasses can
    # take seconds to answer and the sample looks stale): keep sampling
    # until both reads answer within 0.5 s, at most 5 tries
    for _ in range(5):
        h0 = time.time(); info = await api_eval(pg, "system", "sys.info"); h1 = time.time()
        h2 = time.time(); t_browser = (await pg.evaluate("()=>Date.now()")) / 1000.0; h3 = time.time()
        lat_d, lat_b = h1 - h0, h3 - h2
        if max(lat_d, lat_b) < 0.5:
            break
    ddev = info.get("epoch_ms", 0) / 1000.0
    xfail("system: clock synced (device == browser ±1.5 s)",
          info.get("clock_valid") is True and abs(ddev - t_browser) < 1.5, "clock sync",
          f"valid={info.get('clock_valid')} Δ={ddev - t_browser:+.2f}s (reads {lat_d:.2f}s / {lat_b:.2f}s; browser-host {t_browser - (h2 + h3) / 2:+.2f}s)")
    if ADB:   # second witness with the HOST system clock (adb reads the
        t_h = time.time()          # device's own date, no HTTP in between)
        sync = await pg.evaluate("()=>(async()=>{const r=await fetch('/v1/call',{method:'POST',headers:{Authorization:'Bearer '+vm.S.tok,"
                                 "'Content-Type':'application/json'},body:JSON.stringify({object:'regoggles.system',method:'sys.time.set',args:{epoch_ms: %d}})});return (await r.json()).result})()" % int(t_h * 1000))
        d_sec = int(dev("date +%s").strip() or 0); t1 = time.time()
        check("system: device clock follows a sync from the host clock (adb, ±1 s)",
              abs(d_sec + 0.5 - (t_h + t1) / 2) <= 1, f"sync {sync.get('applied') if isinstance(sync, dict) else sync}, host {(t_h + t1) / 2:.1f} device {d_sec}")
    # key events: the daemon names them input.key.<code>; a simulated press
    # has to land in the table
    det = pg.locator(".tabpane:visible details.adv").filter(has=pg.locator("button", has_text="模拟按下")).first
    await det.locator("summary").click()
    n0 = await vm("vm.S.keyRows.length")
    await det.locator("button", has_text="模拟按下").click()
    ok, _ = await wait_until(pg, "vm.S.keyRows.length > %d" % n0, 8, 0.5)
    row = await vm("vm.S.keyRows[0] || null")
    check("system: a key press shows up in the key table", ok and bool(row) and row.get("act") in ("short", "double"), row)
    await det.locator("summary").click()
    await wait_until(pg, "vm.S.leds.length > 0", 10, 0.5)
    leds = pg.locator(".tabpane:visible .ledrow")
    nled = await leds.count()
    check("system: LEDs listed", nled >= 1, nled)
    if nled:
        row = leds.first
        sw = row.locator(".sw input")
        before = await sw.is_checked()
        await sw.click()
        await pg.wait_for_timeout(1500)
        after = await sw.is_checked()
        check("system: LED toggle flips device state", after != before, f"{before}→{after}")
        await sw.click()
        await pg.wait_for_timeout(1500)
    ota_before = await vm("vm.S.ota.state")
    await pg.locator(".tabpane:visible button.btn.sm", has_text="列出本地包").click()
    await pg.wait_for_timeout(2500)
    check("system: OTA status loaded", ota_before in ("idle", "done", "failed", "downloading", "installing"), ota_before)
    await shot("08-system")
    # WQ firmware card: version stamp + link + install button (never fired for real)
    wqfw = await vm("vm.S.wq.fw")
    check("system: WQ firmware stamp shown",
          re.fullmatch(r"20\d{8}", wqfw or ""), wqfw)
    wqlink = await vm("vm.S.wq.link")
    check("system: WQ link state shown", wqlink in ("ok", "dead", "busy"), wqlink)
    wqbtn = pg.locator(".tabpane:visible button.btn.danger.sm", has_text="安装并重启")
    check("system: WQ install button disabled without an image", await wqbtn.is_disabled())
    # the IO expander's firmware card (only with the module seated); its
    # upgrade asks first — cancelled here, no firmware is touched
    if await vm("vm.S.samd21.present"):
        s21 = pg.locator(".tabpane:visible .card.wide", has_text="IO 扩展模组固件")
        txt = (await s21.text_content()) if await s21.count() else ""
        check("system: IO expander firmware card with its version", await s21.count() == 1 and "build" in txt, txt[:90])
        check("system: IO expander slot shown", (await vm("vm.S.samd21.slot")) in ("A", "B"), await vm("vm.S.samd21.slot"))
        up = s21.locator("button", has_text="升级到镜像自带的版本")
        if await up.count():
            await up.click()
            await pg.wait_for_timeout(400)
            check("system: IO expander upgrade asks first", await pg.locator(".modal").count() == 1)
            await pg.locator(".modal .btn", has_text="取消").first.click()
            await pg.wait_for_timeout(300)
            check("system: IO expander upgrade cancelled", await pg.locator(".modal").count() == 0)
        else:
            skip("system: IO expander upgrade asks first", "module already on the image's firmware")
    # reboot modal → cancel
    await pg.locator(".tabpane:visible button.btn.danger.sm", has_text="重启设备").first.click()
    await pg.wait_for_timeout(400)
    check("system: reboot asks for confirmation", await pg.locator(".modal").count() == 1)
    await pg.locator(".modal .btn", has_text="取消").first.click()
    await pg.wait_for_timeout(300)
    check("system: reboot cancelled", await pg.locator(".modal").count() == 0)
    check("system: device still alive after cancel", await pg.locator("header").count() == 1)
    # factory reset modal → cancel (the real erase is verified over adb, never from the page)
    await pg.locator(".tabpane:visible button.btn.danger.sm", has_text="恢复出厂").first.click()
    await pg.wait_for_timeout(400)
    check("system: factory reset asks for confirmation (says what it erases)",
          await pg.locator(".modal").count() == 1 and "录像" in (await pg.locator(".modal").text_content()))
    await pg.locator(".modal .btn", has_text="取消").first.click()
    await pg.wait_for_timeout(300)
    check("system: factory reset cancelled", await pg.locator(".modal").count() == 0)
    # password change: a wrong current password is refused with a readable reason
    pw = pg.locator(".tabpane:visible input[type=password]")
    await pw.nth(0).fill("definitely-wrong")
    await pw.nth(1).fill("whatever-new-9")
    await pg.locator(".tabpane:visible button.btn.sm", has_text="修改密码").click()
    await pg.wait_for_timeout(1500)
    check("system: wrong current password is refused", "当前密码" in (await pg.locator("#toast").text_content())
          and "err" in (await pg.locator("#toast").get_attribute("class")))

    # dev
    await tab("开发者")
    await pg.wait_for_timeout(4000)
    ev = await pg.locator(".tabpane:visible .card table tr").count()
    check("dev: events stream fills", ev >= 2, ev)
    logs = await vm("vm.S.log.list.map(l => l.name)")
    check("dev: device logs listed (incl. the kernel log)", isinstance(logs, list) and len(logs) >= 2 and "dmesg" in logs, logs)
    await wait_until(pg, "(vm.S.log.text || '').length > 0", 10, 0.5)
    check("dev: log tail shown", len((await vm("vm.S.log.text")) or "") > 0)
    check("dev: support bundle link present", await pg.locator(".tabpane:visible a.btn", has_text="支持包").count() == 1)
    await pg.locator(".tabpane:visible button.btn.pri.sm", has_text="调用").click()
    out = ""
    for _ in range(10):        # the invoke card's <pre> is the last one on the tab
        await pg.wait_for_timeout(800)
        out = await pg.locator(".tabpane:visible pre.out").last.text_content() if await pg.locator(".tabpane:visible pre.out").count() else ""
        if out and not out.startswith("…"):
            break
    check("dev: ubus runner returns JSON", "model" in out or "{" in out, out[:80])
    await shot("09-dev")
    check("dev: events saw the radio cycle", "wifi.radio" in (await pg.locator(".tabpane:visible").text_content()), "")
    real_cons = real_errors()
    check("zero JS errors (desktop)", not errs, errs[:3])
    check("zero console errors (desktop)", not real_cons, real_cons[:3])

    # ── real reboot: the console must come back on its own ──────
    if not a.no_reboot:
        # device logs live on tmpfs and die with the reboot: keep them
        if ADB:
            logs = dev("for f in /tmp/regoggles-sysd.log /tmp/regoggles-camerad.log /tmp/regogglesd.log; do echo \"=== $f\"; tail -60 $f; done; echo '=== boots'; tail -5 /mnt/UDISK/regoggles-boots.log 2>/dev/null")
            try:
                os.makedirs(a.shots, exist_ok=True)
                with open(os.path.join(a.shots, "device-logs.txt"), "w") as f:
                    f.write(logs or "")
            except OSError:
                pass
        seq0 = dev("awk '/boot_seq/{print $2}' /mnt/UDISK/regoggles-clock")
        up0 = dev("cut -d. -f1 /proc/uptime")
        await tab("系统")
        await pg.wait_for_timeout(800)
        await pg.locator(".tabpane:visible button.btn.danger.sm", has_text="重启设备").first.click()
        await pg.wait_for_timeout(400)
        await pg.locator(".modal .btn.danger", has_text="确定").click()      # 1st confirm
        await pg.wait_for_timeout(500)
        await pg.locator(".modal .btn.danger", has_text="确定").click()      # 2nd confirm
        ok, dt = await wait_until(pg, "vm.S.offline === true", 25, 0.5)
        check("reboot: console goes offline while the glasses restart", ok, f"{dt} s")
        await shot("10-rebooting")
        # tokens live in memory on the glasses: the console signs in again
        # the uptime must be the NEW boot's (a stale pre-reboot value
        # must not pass this)
        # the boot_seq gate makes a stale pre-reboot uptime impossible (a
        # device that was up for only a few minutes before reads "< 200" too)
        fresh = "vm.S.dev.uptime > 0 && vm.S.dev.uptime < 200"
        if seq0 is not None and seq0.strip().isdigit():
            fresh += " && vm.S.dev.bootSeq === %d" % (int(seq0.strip()) + 1)
        ok, dt = await wait_until(pg, "vm.S.entered === true && vm.S.offline === false && " + fresh, 150, 1.5)
        check("reboot: console signs back in and is online", ok, f"{dt} s after reboot")
        if not ok:
            # why: the page's own words
            print("   page after the reboot:", await vm(
                "JSON.stringify({entered:S.entered, offline:S.offline, linked:S.linked, tok:!!S.tok, "
                "loginVisible:!!document.querySelector('#login') && getComputedStyle(document.querySelector('#login')).display !== 'none', "
                "up:S.dev.uptime, seq:S.dev.bootSeq, toast:S.toast})"), flush=True)
            await shot("10-reboot-stuck")
        if ok:
            up = await vm("vm.S.dev.uptime")
            check("reboot: device really restarted (uptime small)", up < 150, f"uptime {up}s")
            if up0 is not None:
                check("reboot: adb sees a fresh boot", int(dev("cut -d. -f1 /proc/uptime").strip() or 9999) < 200, dev("cut -d. -f1 /proc/uptime").strip())
            if seq0 is not None:
                seq1 = dev("awk '/boot_seq/{print $2}' /mnt/UDISK/regoggles-clock")
                try:
                    check("reboot: exactly one boot counted", int(seq1.strip()) == int(seq0.strip()) + 1, "boot_seq %s → %s" % (seq0.strip(), seq1.strip()))
                except ValueError:
                    check("reboot: exactly one boot counted", False, "boot_seq %s → %s" % (seq0.strip(), seq1.strip()))
            check("reboot: camera tab renders again", await pg.locator(".tabs button").count() == 10)
            await tab("总览")
            await pg.wait_for_timeout(2500)
            check("reboot: overview populated", (await vm("vm.S.stats.cpu")) is not None and (await vm("vm.S.wifi.ssid")) == ssid, await vm("vm.S.wifi.ssid"))
            await shot("11-after-reboot")
        errs2 = [e for e in errs]
        check("zero JS errors across the reboot", not errs2, errs2[:3])
    else:
        skip("reboot: real reboot + auto sign-in", "--no-reboot")
    await ctx.close()


async def main():
    global ADB
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="192.168.9.1")
    ap.add_argument("--password", default=os.environ.get("RG_PW", ""))
    ap.add_argument("--user", default="root")
    ap.add_argument("--mobile", action="store_true", help="also run the 390px pass")
    ap.add_argument("--no-reboot", action="store_true", help="skip the real reboot at the end")
    ap.add_argument("--adb", default=os.environ.get("RG_ADB", ""),
                    help="adb serial for device-side truth checks")
    ap.add_argument("--shots", default="/tmp/e2e", help="screenshot dir")
    ap.add_argument("--until", default="", choices=["", "overview", "camera", "files", "sensors", "audio"],
                    help="stop after that section (for iterating on one tab)")
    a = ap.parse_args()
    if not a.password:
        print("RG_PW (glasses root password) not set")
        return 2
    ADB = a.adb
    os.makedirs(a.shots, exist_ok=True)
    base = f"http://{a.host}/debug"   # the debug console
    t0 = time.time()

    async with async_playwright() as p:
        browser = await p.chromium.launch()
        try:
            await desktop_pass(a, browser, base)
        except Exception as ex:
            check("bench ran to the end", False, repr(ex)[:120])
            traceback.print_exc()
        # ── mobile pass ────────────────────────────────────────────
        if a.mobile:
            ctx = await browser.new_context(viewport={"width": 390, "height": 844})
            pg = await ctx.new_page()
            errs, cons = [], []
            pg.on("pageerror", lambda e: errs.append(str(e)[:200]))
            pg.on("console", lambda m: cons.append(m.text[:200]) if m.type == "error" else None)
            try:
                await pg.goto(base, timeout=20000)
                for _ in range(3):      # a page that did not render gets a reload
                    if await pg.locator("#login input:visible").count() >= 2:
                        break
                    await pg.reload(timeout=20000)
                    await pg.wait_for_timeout(1500)
                vis = pg.locator("#login input:visible")
                await pg.wait_for_selector("#login input:visible", timeout=15000)
                await vis.nth(0).fill(a.user)
                await vis.nth(1).fill(a.password)
                await pg.locator("#login button.pri").click()
                await pg.wait_for_timeout(3000)
                check("mobile: console entered", await pg.locator(".tabs button").count() == 10)
                check("mobile: tab bar at bottom", await pg.evaluate("()=>getComputedStyle(document.querySelector('.tabs')).position") == "fixed")
                for name in ["总览", "相机", "文件", "网络", "系统"]:
                    await pg.locator(".tabs button", has_text=name).click()
                    await pg.wait_for_timeout(1200)
                    await pg.screenshot(path=f"{a.shots}/m-{name}.png", full_page=True)
                ov = await pg.evaluate("(()=>{const b=document.body;return b.scrollWidth-b.clientWidth})()")
                check("mobile: no horizontal overflow", ov <= 2, ov)
                check("zero JS errors (mobile)", not errs, errs[:3])
            except Exception as ex:
                check("mobile pass ran to the end", False, repr(ex)[:120])
            finally:
                await ctx.close()
        await browser.close()

    fails = [r for r in RESULTS if not r[1]]
    print("\n=== %d checks, %d passed, %d failed, %d skipped, %d known-fail (%.0fs) ===" % (
        len(RESULTS), len(RESULTS) - len(fails), len(fails), SKIPS, XFAILS, time.time() - t0))
    for r in fails:
        print("   FAIL", r[0], "|", r[2])
    return 0 if not fails else 1


if __name__ == "__main__":
    try:
        sys.exit(asyncio.run(main()))
    except KeyboardInterrupt:
        sys.exit(130)
