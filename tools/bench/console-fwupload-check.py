"""console-fwupload-check.py — the debug console's "upload a local firmware and upgrade" on the glasses.

Real Chromium against the real /debug console on the glasses, a real upload + install of the
camera-2 bridge firmware (the same version again: it is written to the unused slot and
switched to):
  1. System tab: the camera-2 bridge card has the pick button + "上传本地固件并升级 →" (disabled until a file is picked)
  2. picking the bundled PY32 image, clicking it: the confirmation names the file and the unused slot;
     cancelled → nothing is sent (status install_id unchanged)
  3. again and confirmed: upload 202, install accepted, progress to done, the active slot is the one that was unused
  4. English labels after switching to EN
  5. zero page errors

jump host (the glasses at 192.168.9.1 over USB, RG_PW in the environment):

    python3 /tmp/console-fwupload-check.py /tmp/py32.bin

The argument is a module image on the jump host (the bundled one is
/usr/share/regoggles/firmware/py32.bin on the glasses). The IO expander card uses the
same upload path and is not exercised when the module is absent. Exit code 0 iff
every check passed.
"""
import asyncio, http.client, json, os, sys, time
from playwright.async_api import async_playwright

HOST = "192.168.9.1"
PW = os.environ["RG_PW"]
IMG = sys.argv[1]
R = []

def check(name, ok, detail=""):
    R.append(bool(ok))
    print("%s %-62s %s" % ("PASS" if ok else "FAIL", name, str(detail)[:120]), flush=True)

def call(obj, meth, args=None, tok=None, t=30):
    c = http.client.HTTPConnection(HOST, 80, timeout=t); h = {"Content-Type": "application/json"}
    if tok: h["Authorization"] = "Bearer " + tok
    c.request("POST", "/v1/call", body=json.dumps({"object": "regoggles." + obj, "method": meth, "args": args or {}}).encode(), headers=h)
    r = c.getresponse(); b = r.read(); c.close()
    try: j = json.loads(b)
    except Exception: j = {}
    return r.status, (j.get("result") if r.status == 200 else j)

def py32(tok):
    return call("ota", "ota.py32.status", None, tok)[1]

async def main():
    st, r = call("auth", "auth.login", {"user": "root", "password": PW}); tok = r.get("token", "")
    before = py32(tok)
    print("before: slot %s inactive %s version %s build %s install %s" % (before.get("slot"), before.get("inactive_slot"), before.get("version"), before.get("build"), before.get("install")))
    unused = before.get("inactive_slot")
    async with async_playwright() as a:
        browser = await a.chromium.launch()
        pg = await browser.new_page(viewport={"width": 1280, "height": 900})
        errors = []
        pg.on("pageerror", lambda e: errors.append(str(e)))
        await pg.goto("http://%s/debug" % HOST, timeout=20000)
        v = pg.locator("#login input:visible")
        await v.nth(0).fill("root"); await v.nth(1).fill(PW)
        await pg.locator("#login button.pri").click()
        await pg.wait_for_selector(".tabs button", timeout=20000)
        await pg.locator(".tabs button", has_text="系统").click()
        await pg.wait_for_timeout(1500)
        card = pg.locator(".card", has_text="相机模组桥固件").first
        check("camera-2 bridge card shown", await card.count() == 1)
        up = card.locator("button", has_text="上传本地固件并升级")
        btns = card.locator("button")
        texts = [(x or "").strip() for x in await btns.all_text_contents()]
        i_up = [i for i, x in enumerate(texts) if "上传本地固件并升级" in x]
        i_pick = i_up[0] - 1 if i_up else -1
        pick = btns.nth(i_pick) if i_pick >= 0 else up
        check("pick + upload-and-upgrade buttons", len(i_up) == 1 and i_pick >= 0 and texts[i_pick] == "选择文件", texts)
        check("upload-and-upgrade disabled before a file is picked", await up.is_disabled())
        fi = card.locator("input[type=file]")
        await fi.set_input_files(IMG)
        await pg.wait_for_timeout(300)
        check("the picked file's name replaces 选择文件", os.path.basename(IMG) in (await pick.text_content()), await pick.text_content())
        check("upload-and-upgrade enabled after picking", not await up.is_disabled())
        await up.click()
        await pg.wait_for_selector(".modal", timeout=10000)
        body = (await pg.locator(".modal").text_content()).strip()
        check("confirmation names the file and the unused slot", os.path.basename(IMG) in body and ("槽（%s）" % unused) in body, body[:110])
        await pg.locator(".modal button", has_text="取消").click()
        await pg.wait_for_timeout(1200)
        check("cancelled: nothing sent", py32(tok).get("install", {}).get("install_id") == before.get("install", {}).get("install_id"))
        await up.click()
        await pg.wait_for_selector(".modal", timeout=10000)
        await pg.locator(".modal button").last.click()
        await pg.wait_for_timeout(2500)
        mid = py32(tok)
        print("after confirm: install %s" % mid.get("install"))
        check("install accepted and running", mid.get("install", {}).get("state") in ("installing", "done", "verifying", "trial"), mid.get("install"))
        t0 = time.time(); stt = mid
        while time.time() - t0 < 120:
            stt = py32(tok)
            s = stt.get("install", {}).get("state")
            if s in ("done", "failed") and stt.get("slot") == unused and not stt.get("trial"):
                break
            time.sleep(2)
        print("end: slot %s trial %s version %s build %s install %s (%.0f s)" % (stt.get("slot"), stt.get("trial"), stt.get("version"), stt.get("build"), stt.get("install"), time.time() - t0))
        check("install finished and the unused slot is now active, confirmed", stt.get("install", {}).get("state") == "done" and stt.get("slot") == unused and not stt.get("trial"))
        check("same version and build after the round trip", (stt.get("version"), stt.get("build")) == (before.get("version"), before.get("build")))
        await pg.wait_for_timeout(6000)
        tag = (await card.locator("h3 .tag").text_content()).strip()
        check("the card shows the new slot's firmware version", tag == stt.get("version"), tag)
        await pg.locator("button", has_text="EN").first.click()
        await pg.wait_for_timeout(500)
        card_en = pg.locator(".card", has_text="Camera-2 bridge firmware").first
        check("EN labels", await card_en.locator("button", has_text="Upload a local firmware and upgrade").count() == 1)
        await pg.screenshot(path="/tmp/console-fwupload.png", full_page=False)
        check("no page errors", not errors, errors[:2])
        await browser.close()
    n = sum(R)
    print("== %d/%d PASS" % (n, len(R)))
    return 0 if n == len(R) else 1

if __name__ == "__main__":
    try:
        rc = asyncio.run(main())
    except Exception:
        import traceback; traceback.print_exc(); rc = 1
    sys.exit(rc)
