#!/usr/bin/env python3
"""console-fwbar-check.py — the console's firmware-update bar, offline.

Real Chromium, the real console.html and its vendored Vue, every /v1/call
answered by a mock: no glasses, no firmware touched. Workstation (python3
with Playwright + chromium):

    python3 tools/bench/console-fwbar-check.py            # from anywhere
    FWBAR_SHOTS=/tmp/shots python3 tools/bench/console-fwbar-check.py

What it proves, at 1280 and at 390 px (every visibility claim is read back
with getComputedStyle):
  shown when a chip's firmware differs from the image's (name, both
  versions), on every tab; each firmware has its own 升级 button, which asks
  for confirmation first and — cancelled — sends nothing; 忽略 hides the bar
  until the page is reloaded (= the next login) or another firmware comes up;
  gone when everything matches; a module without a bootloader is not offered.
Exit code 0 iff every check passed.
"""
import asyncio
import json
import os
import sys
import time

from playwright.async_api import async_playwright

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, "..", "..", "packages", "regoggles-console-debug", "files")
SHOTS = os.environ.get("FWBAR_SHOTS", "")    # directory for screenshots (optional)
HTML = open(os.path.join(ROOT, 'console.html'), encoding='utf-8').read()
VUE = open(os.path.join(ROOT, 'vendor', 'vue.js'), encoding='utf-8').read()
ORIGIN = 'http://glasses.test'
ST = {'py32': 'differs', 'wq': 'same', 'installs': []}
R = []


def check(name, ok, detail=''):
    R.append(bool(ok))
    print('%s %-58s %s' % ('PASS' if ok else 'FAIL', name, str(detail)[:110]), flush=True)


def py32_status():
    common = {'present': True, 'boot': False, 'trial': False, 'strikes': 0, 'reset_cause': 0,
              'bundled': {'version': '0x52', 'build': 'ada1c9a7',
                          'path': '/usr/share/regoggles/firmware/py32.bin', 'ok': True},
              'install': {'state': 'idle', 'install_id': 0, 'pct': 0}}
    if ST['py32'] == 'noboot':          # the debugger-only firmware: nothing to offer
        return dict(common, bootloader=False, version='0x4c', build='00000000', slot='A',
                    inactive_slot='', slots={'a': True, 'b': False}, update_available=True)
    diff = ST['py32'] == 'differs'
    return dict(common, bootloader=True, version='0x51' if diff else '0x52', build='ada1c9a7',
                slot='A', inactive_slot='B', slots={'a': True, 'b': False}, update_available=diff)


def call(method):
    """What /v1/call answers. Anything not listed here answers {}."""
    if method == 'auth.login':
        return {'token': 't', 'role': 'admin'}
    if method == 'api.manifest':
        return {'api': {'objects': {}}}
    if method == 'sys.info':
        return {'model': 'reGoggles', 'fw_version': '0.0.5', 'uptime_s': 100,
                'epoch_ms': int(time.time() * 1000), 'clock_valid': True, 'slot': 'A'}
    if method == 'ota.wq.status':
        diff = ST['wq'] == 'differs'
        return {'present': True, 'fw': '2026120701' if diff else '2026120707', 'link': 'ok',
                'bundled': {'version': '2026120707', 'path': '/usr/share/regoggles/firmware/wq.bin', 'ok': True},
                'update_available': diff,
                'install': {'state': 'idle', 'install_id': 0, 'pct': 0}}
    if method == 'ota.py32.status':
        return py32_status()
    if method in ('ota.py32.install', 'ota.wq.install'):
        ST['installs'].append(method)
        return {'accepted': True, 'install_id': 1, 'size': 1}
    return {}


async def handle(route):
    req = route.request
    url = req.url
    if url.endswith('/vendor/vue.js'):
        await route.fulfill(status=200, content_type='application/javascript', body=VUE)
    elif '/v1/call' in url:
        body = {}
        try:
            body = json.loads(req.post_data or '{}')
        except ValueError:
            pass
        await route.fulfill(status=200, content_type='application/json',
                            body=json.dumps({'result': call(body.get('method'))}))
    elif url.rstrip('/') in (ORIGIN, ORIGIN + '/index.html'):
        await route.fulfill(status=200, content_type='text/html', body=HTML)
    else:
        await route.fulfill(status=404, body='')


async def shot(pg, tag, name):
    if SHOTS:
        os.makedirs(SHOTS, exist_ok=True)
        await pg.screenshot(path=os.path.join(SHOTS, '%s-%s.png' % (tag, name)), full_page=False)


async def laid_out(loc):
    """Visible according to the layout, not only present in the DOM."""
    return await loc.count() == 1 and await loc.evaluate(
        "e=>{const s=getComputedStyle(e);return s.display!=='none'&&s.visibility!=='hidden'&&e.offsetHeight>0}")


async def run(browser, viewport, tag):
    ST.update({'py32': 'differs', 'wq': 'same', 'installs': []})
    ctx = await browser.new_context(viewport=viewport)
    pg = await ctx.new_page()
    errs = []
    pg.on('pageerror', lambda e: errs.append(str(e)[:160]))
    await pg.route('**/*', handle)
    await pg.goto(ORIGIN + '/')
    await pg.wait_for_timeout(1200)
    await pg.locator('#login input:visible').nth(0).fill('root')
    await pg.locator('#login input:visible').nth(1).fill('x')
    await pg.locator('#login button.pri').click()
    await pg.wait_for_timeout(2500)
    bar = pg.locator('.fwbar')

    async def text():
        return (await bar.text_content()) if await bar.count() else ''

    async def groups():
        """Per firmware group: its button count and its version text."""
        if not await bar.count():
            return []
        return await bar.evaluate("e=>[...e.querySelectorAll('.fwi')].map(g=>[g.querySelectorAll('button').length,"
                                  "g.querySelector('.mono').textContent])")

    async def overflows():
        return await bar.count() == 1 and await bar.evaluate('e=>e.scrollWidth > e.clientWidth')

    async def login_again():
        await pg.reload()
        for _ in range(40):
            await pg.wait_for_timeout(500)
            try:
                if await pg.evaluate('()=>!!(window.vm && vm.S.entered)'):
                    break
            except Exception:
                pass          # page still loading
        await pg.wait_for_timeout(1200)

    check('%s: console entered' % tag, await pg.evaluate('()=>vm.S.entered'))
    check('%s: bar shown for a differing firmware' % tag, await laid_out(bar), (await text()).strip())
    txt = await text()
    check('%s: bar names the chip and both versions' % tag,
          '相机模组桥固件' in txt and '0x51' in txt and '0x52' in txt)
    box = await bar.bounding_box()
    check('%s: bar fits the viewport width' % tag,
          box and box['x'] >= 0 and box['x'] + box['width'] <= viewport['width'] + 1, box)
    await shot(pg, tag, 'bar')

    await pg.locator('.tabs button', has_text='相机').click()
    await pg.wait_for_timeout(800)
    check('%s: bar stays on another tab' % tag, await laid_out(bar))

    # 升级 asks first; cancelled, nothing is sent
    await bar.locator('button', has_text='升级').first.click()
    await pg.wait_for_timeout(500)
    modal = pg.locator('.modal')
    check('%s: upgrade asks for confirmation' % tag,
          await modal.count() == 1 and '升级' in (await modal.text_content()))
    await shot(pg, tag, 'confirm')
    await modal.locator('.btn', has_text='取消').first.click()
    await pg.wait_for_timeout(300)
    check('%s: cancel sends no install' % tag, await modal.count() == 0 and not ST['installs'], ST['installs'])
    check('%s: cancel leaves the system tab with the card' % tag,
          await pg.locator('.tabpane:visible h3', has_text='相机模组桥固件').count() == 1)

    # 忽略
    await bar.locator('button', has_text='忽略').click()
    await pg.wait_for_timeout(300)
    check('%s: ignore hides the bar' % tag, await bar.count() == 0)
    await pg.evaluate('()=>vm.refreshAll()')
    await pg.wait_for_timeout(1500)
    check('%s: ignore holds while the page stays open' % tag, await bar.count() == 0)

    # another firmware coming up breaks the ignore; each has its own button
    ST['wq'] = 'differs'
    await pg.evaluate('()=>vm.wqRefresh()')
    await pg.wait_for_timeout(400)
    t2 = await text()
    check('%s: another pending firmware shows the bar again' % tag,
          await bar.count() == 1 and '协处理器固件' in t2 and '相机模组桥固件' in t2, t2.strip())
    grp = await groups()
    check('%s: each firmware carries its own upgrade button' % tag,
          len(grp) == 2 and all(g[0] == 1 for g in grp) and '2026120701' in grp[0][1] and '0x51' in grp[1][1], grp)
    check('%s: two firmwares do not overflow the bar' % tag, not await overflows())
    await shot(pg, tag, 'two')
    ST['wq'] = 'same'
    await pg.evaluate('()=>vm.wqRefresh()')
    await pg.wait_for_timeout(400)

    # a reload is the next login: asked again
    await login_again()
    check('%s: back after a new login (reload)' % tag, await bar.count() == 1)

    # everything matches: nothing
    ST['py32'] = 'same'
    await pg.evaluate('()=>vm.refreshAll()')
    await pg.wait_for_timeout(1500)
    check('%s: gone once the firmware matches' % tag, await bar.count() == 0)

    # no bootloader: cannot be upgraded in place, so it is not offered here
    ST['py32'] = 'noboot'
    await pg.evaluate('()=>vm.py32Refresh()')
    await pg.wait_for_timeout(500)
    check('%s: a module without a bootloader is not offered in the bar' % tag, await bar.count() == 0)
    ST['py32'] = 'differs'

    check('%s: no page errors' % tag, not errs, errs[:2])
    check('%s: no install was sent by the UI under test' % tag, not ST['installs'], ST['installs'])
    await ctx.close()


async def main():
    async with async_playwright() as p:
        browser = await p.chromium.launch()
        await run(browser, {'width': 1280, 'height': 900}, 'desktop')
        await run(browser, {'width': 390, 'height': 844}, 'mobile')
        await browser.close()
    ok = sum(R)
    print('==== %d checks, %d passed, %d failed ====' % (len(R), ok, len(R) - ok))
    return 0 if all(R) else 1


if __name__ == '__main__':
    sys.exit(asyncio.run(main()))
