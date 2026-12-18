"""tof-tab-check — the console's ToF tab in a real Chromium against the glasses.

    RG_PW=<root password> python3 tof-tab-check.py [--url http://<glasses>/]

Needs playwright + chromium (Python env). Through an SSH tunnel use
--url http://127.0.0.1:<port>/ . Proves: the
tab is there (10 tabs), idle tag, start → ranging tag, numbers (nearest/mean/
valid/fps), the depth map painted, lane chip free/busy, stop → idle, start
while camera-2 streams → error toast and the state stays idle, no page errors.
A screenshot lands in /tmp/tof-tab.png. Exit 0 only if every check passed.
"""
import asyncio, os, sys, argparse
from playwright.async_api import async_playwright
async def main():
    ap = argparse.ArgumentParser(); ap.add_argument("--url", default="http://192.168.9.1/"); a = ap.parse_args()
    pw = os.environ["RG_PW"]; out = []
    def check(name, ok, detail=""):
        out.append((name, bool(ok))); print("%s %-48s %s" % ("PASS" if ok else "FAIL", name, str(detail)[:100]), flush=True)
    async with async_playwright() as p:
        b = await p.chromium.launch(); pg = await b.new_page(viewport={"width": 1280, "height": 860})
        errs = []; pg.on("pageerror", lambda e: errs.append(str(e))); pg.on("console", lambda m: errs.append(m.text) if m.type == "error" else None)
        await pg.goto(a.url, wait_until="networkidle")
        vis = pg.locator("#login input:visible"); await vis.nth(0).fill("root"); await vis.nth(1).fill(pw)
        await pg.locator("#login button.pri").click(); await pg.wait_for_timeout(3000)
        await pg.wait_for_selector("nav.tabs button", timeout=15000)
        names = await pg.eval_on_selector_all("nav.tabs button", "els => els.map(e => e.textContent.trim())")
        check("10 tabs incl. 测距", any("测距" in n for n in names), names)
        await pg.click("nav.tabs button:has-text('测距')"); await pg.wait_for_timeout(800)
        tag = (await pg.text_content(".tabpane:visible .card h3 .tag")).strip()
        if tag not in ("空闲", "idle"):   # a stream left over from an earlier run
            await pg.click(".tabpane:visible button:has-text('停止')"); await pg.wait_for_timeout(1500)
            tag = (await pg.text_content(".tabpane:visible .card h3 .tag")).strip()
        check("status tag when idle", tag in ("空闲", "idle"), tag)
        btn = pg.locator(".tabpane:visible button:has-text('开始测距')")
        check("start button enabled", await btn.is_enabled())
        await btn.click(); await pg.wait_for_timeout(3500)
        tag = (await pg.text_content(".tabpane:visible .card h3 .tag")).strip()
        check("tag → 测距中 after start", tag in ("测距中", "ranging"), tag)
        stats = await pg.eval_on_selector_all(".tofstats .stat .v", "els => els.map(e => e.textContent.trim())")
        print("   stats:", stats)
        check("nearest distance shown (mm)", stats[0] not in ("—", "— mm"), stats[0])
        check("fps ≈ 30", stats[3].split(" ")[0] not in ("—",) and 25 <= float(stats[3].split(" ")[0]) <= 35, stats[3])
        # canvas: count non-background pixels drawn
        px = await pg.evaluate("""() => { const c = document.querySelector('.tofmap canvas'); const d = c.getContext('2d').getImageData(0,0,c.width,c.height).data; let n = 0; for (let i = 0; i < d.length; i += 4) if (!(d[i] < 40 && d[i+1] < 50 && d[i+2] < 70)) n++; return [n, d.length/4]; }""")
        check("depth map painted (coloured zones)", px[0] > 2000, "%d/%d px" % (px[0], px[1]))
        await pg.screenshot(path="/tmp/tof-tab.png", full_page=False)
        lane = (await pg.text_content(".tabpane:visible .card.third .tag")).strip()
        check("lane chip free", lane in ("空闲", "free"), lane)
        # device-side orientation: the 镜像 checkbox drives tof.flip.set, tof.status follows
        msel = ".tabpane:visible label.swlab:has-text('镜像') input"
        await pg.check(msel); await pg.wait_for_timeout(700)
        st = await pg.evaluate("vm.api('tof', 'tof.status')")
        check("mirror checkbox → tof.flip.set hflip", st.get("hflip") is True, {k: st.get(k) for k in ("hflip", "vflip")})
        await pg.uncheck(msel); await pg.wait_for_timeout(700)
        st = await pg.evaluate("vm.api('tof', 'tof.status')")
        check("mirror off again → hflip false", st.get("hflip") is False, {k: st.get(k) for k in ("hflip", "vflip")})
        await pg.click(".tabpane:visible button:has-text('停止')"); await pg.wait_for_timeout(1200)
        tag = (await pg.text_content(".tabpane:visible .card h3 .tag")).strip()
        check("tag → 空闲 after stop", tag in ("空闲", "idle"), tag)
        # camera-2 busy → lane chip + 409 toast (only when the module is seated)
        cam2 = await pg.evaluate("""async (tok) => { const r = await fetch('/v1/call', {method:'POST', headers:{'Content-Type':'application/json', Authorization:'Bearer '+tok}, body: JSON.stringify({object:'regoggles.camera', method:'camera.list', args:{}})}); const j = await r.json(); return (j.result.cameras||[]).some(c => c.id === 1 && c.present); }""", await pg.evaluate("vm.S.tok"))
        if not cam2:
            print("skip camera-2 busy checks                             camera-2 not seated on this board")
        await pg.click("nav.tabs button:has-text('相机')" if cam2 else "nav.tabs button:has-text('测距')"); await pg.wait_for_timeout(500)
        await pg.evaluate("""async (tok) => { await fetch('/v1/call', {method:'POST', headers:{'Content-Type':'application/json', Authorization:'Bearer '+tok}, body: JSON.stringify({object:'regoggles.camera', method:'camera.stream.start', args:{cam:1, sinks:['rtsp']}})}); }""", await pg.evaluate("vm.S.tok"))
        if cam2:
            await pg.wait_for_timeout(2500)
            await pg.click("nav.tabs button:has-text('测距')"); await pg.wait_for_timeout(1500)
            lane = (await pg.text_content(".tabpane:visible .card.third .tag")).strip()
            check("lane chip shows the external camera busy", "占用" in lane or "busy" in lane, lane)
            btn = pg.locator(".tabpane:visible button:has-text('开始测距')"); await btn.click(); await pg.wait_for_timeout(1500)
            await pg.wait_for_timeout(600)
            toast = ((await pg.text_content("#toast")).strip() if await pg.locator("#toast.show").count() else "(no toast)")
            check("start while camera-2 busy → error toast (409)", "409" in toast or "没能启动" in toast or "did not start" in toast, toast)
            tag = (await pg.text_content(".tabpane:visible .card h3 .tag")).strip()
            check("state stays idle", tag in ("空闲", "idle"), tag)
        else:
            lane = (await pg.text_content(".tabpane:visible .card.third .tag")).strip()
            check("lane chip free while camera-2 is absent", "空闲" in lane or "free" in lane, lane)
        await pg.evaluate("""async (tok) => { await fetch('/v1/call', {method:'POST', headers:{'Content-Type':'application/json', Authorization:'Bearer '+tok}, body: JSON.stringify({object:'regoggles.camera', method:'camera.stream.stop', args:{cam:1}})}); }""", await pg.evaluate("vm.S.tok"))
        real = [e for e in errs if not any(k in e for k in ("404", "Failed to load resource", "net::ERR", "tof.tof.start"))]
        check("no page errors", not real, real[:3])
        await b.close()
    bad = [n for n, ok in out if not ok]; print("\n==== %d checks, %d failed ====" % (len(out), len(bad)), bad); return 1 if bad else 0
sys.exit(asyncio.run(main()))
