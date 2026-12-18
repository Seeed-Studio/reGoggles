#!/usr/bin/env python3
"""io-tab-check — the console's IO extension tab in a real Chromium against the glasses.

    RG_PW=<root password> python3 io-tab-check.py [--url http://<glasses>/]

Needs playwright + chromium (Python env). Through an SSH tunnel use
--url http://127.0.0.1:<port>/ .

Proves: the tab is there and sits right of the audio tab; the status card
(slot power, driver binding, protocol self-check) reads the module and the
check button refreshes it; GPIO group high/low and one line at a time (a second line must not drop
the first); PWM one channel by slider and all four by preset; ADC read shows four
values and polling advances; BMP280 read shows temperature/pressure and polling
advances; i2cdetect finds the address list and the chips render; no error toast,
no page errors. Leaves the module in its default state (GPIO inputs, PWM off).
A screenshot lands in /tmp/io-tab.png. Exit 0 only if every check passed.
"""
import argparse
import asyncio
import os
import sys

from playwright.async_api import async_playwright

TAB = "IO 扩展"


async def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--url", default="http://192.168.9.1/debug")
    a = ap.parse_args()
    pw = os.environ["RG_PW"]
    out = []

    def check(name, ok, detail=""):
        out.append((name, bool(ok)))
        print("%s %-52s %s" % ("PASS" if ok else "FAIL", name, str(detail)[:140]), flush=True)

    async with async_playwright() as p:
        b = await p.chromium.launch()
        pg = await b.new_page(viewport={"width": 1280, "height": 900})
        errs = []
        pg.on("pageerror", lambda e: errs.append(str(e)))
        pg.on("console", lambda m: errs.append(m.text) if m.type == "error" else None)
        await pg.goto(a.url, wait_until="networkidle")
        if await pg.locator("input[placeholder='用户名']").count():
            await pg.fill("input[placeholder='用户名']", "root")
            await pg.fill("input[placeholder='密码']", pw)
            await pg.locator("button", has_text="登 录").click()
        elif await pg.locator("#device-login-user").count():
            await pg.fill("#device-login-user", "root")
            await pg.fill("#device-login-password", pw)
            await pg.locator("button", has_text="验证并进入").click()
        else:
            vis = pg.locator("#login input:visible")
            await vis.nth(0).fill("root")
            await vis.nth(1).fill(pw)
            await pg.locator("#login button.pri").click()
        await pg.wait_for_timeout(7000)

        async def vm(expr):
            return await pg.evaluate(expr)

        io_tab = pg.get_by_text(TAB, exact=True)
        if await io_tab.count() == 0:
            io_tab = pg.locator("button", has_text=TAB)
        check("debug console loaded and IO tab present", await io_tab.count() > 0)
        await io_tab.first.click()
        await pg.wait_for_timeout(2500)
        cards = await pg.locator(".tabpane:visible .card").count()
        await pg.screenshot(path="/tmp/io-tab.png", full_page=False)

        st = await vm("vm.api('io', 'io.status')")
        if not st.get("present"):
            check("IO module present (insert it in slot 2)", False, st)
        else:
            check("io.status: module present with an identity", bool(st.get("version")) and bool(st.get("build_id")), st)
            check("seven cards (status / GPIO / IRQ / PWM / ADC / BMP280 / scan)", cards == 7, cards)

            # Pin labels: the silkscreen D number is primary, the SAMD21 net
            # name is secondary. J8/J9 header numbers must not appear: the
            # header pin order changed between the V1.0 and V1.0.1 modules.
            gpio0 = (await pg.locator(".tabpane:visible .card").nth(1).locator(".iorow").nth(0).inner_text()).replace(" ", "")
            check("GPIO row 0 shows D10 + PA16_GPIO", "D10" in gpio0 and "PA16_GPIO" in gpio0, gpio0)
            irq_hdr = await pg.locator(".tabpane:visible .card").nth(2).locator("h3 .sub").inner_text()
            irq0 = (await pg.locator(".tabpane:visible .card").nth(2).locator(".iorow").nth(0).inner_text()).replace(" ", "")
            check("IRQ header is D10-D17 -> PA15 / PH6", "D10–D17" in irq_hdr and "PA15" in irq_hdr, irq_hdr)
            check("IRQ row 0 shows D10 + PA16_GPIO", "D10" in irq0 and "PA16_GPIO" in irq0, irq0)
            pwm0 = (await pg.locator(".tabpane:visible .card").nth(3).locator(".iorow").nth(0).inner_text()).replace(" ", "")
            check("PWM row 0 shows D4 + PA10_PWM", "D4" in pwm0 and "PA10_PWM" in pwm0, pwm0)
            adc0 = (await pg.locator(".tabpane:visible .card").nth(4).locator(".iobmp .stat .l").nth(0).inner_text()).replace(" ", "")
            check("ADC 0 shows D0/A4 + PA04_AIN4", "D0/A4" in adc0 and "PA04_AIN4" in adc0, adc0)
            tabtxt = (await pg.text_content(".tabpane:visible")) or ""
            check("IO tab has no J8/J9 header pin numbers", "J8." not in tabtxt and "J9." not in tabtxt, tabtxt[:120])

            # status card: slot power, driver binding, self-check, and the button
            c0 = (await pg.text_content(".tabpane:visible .card")).replace(" ", "")
            check("status: slot inserted and powered",
                  ("已插入" in c0 and "已上电" in c0) or ("inserted" in c0 and "powered" in c0), c0[:80])
            check("status: driver bound", "已绑定" in c0 or "bound" in c0, c0[:80])
            check("status: self-check OK with the protocol identity",
                  ("通信自检正常" in c0 or "CommunicationOK" in c0) and "0x21" in c0 and "2.3" in c0, c0[:120])
            t1 = await pg.text_content(".tabpane:visible .card h3 .sub")
            await pg.locator(".tabpane:visible .card").nth(0).locator("button", has_text="检查模组").click()
            await pg.wait_for_timeout(1200)
            t2 = await pg.text_content(".tabpane:visible .card h3 .sub")
            check("status: check button refreshes it", t1 != t2, (t1, t2))

            async def card_button(idx, text):
                await pg.locator(".tabpane:visible .card").nth(idx).locator("button", has_text=text).first.click()
                await pg.wait_for_timeout(900)

            # GPIO: all high / all low / one line at a time
            await card_button(1, "全部输出高")
            g = await vm("vm.api('io','io.gpio.get')")
            check("all high -> dir 255 / in 255", g == {"dir": 255, "in": 255}, g)
            await card_button(1, "全部输出低")
            g = await vm("vm.api('io','io.gpio.get')")
            check("all low -> dir 255 / in 0", g == {"dir": 255, "in": 0}, g)
            rows = pg.locator(".tabpane:visible .card").nth(1).locator(".iorow")
            await rows.nth(0).locator("button", has_text="高").click()
            await pg.wait_for_timeout(900)
            g = await vm("vm.api('io','io.gpio.get')")
            check("GPIO0 high -> in bit0 only", g["in"] == 1, g)
            await rows.nth(1).locator("button", has_text="高").click()
            await pg.wait_for_timeout(900)
            g = await vm("vm.api('io','io.gpio.get')")
            check("GPIO1 high keeps GPIO0 high", g["in"] & 3 == 3, g)
            await rows.nth(0).locator("button", has_text="低").click()
            await pg.wait_for_timeout(900)
            g = await vm("vm.api('io','io.gpio.get')")
            check("GPIO0 low leaves GPIO1 high", g["in"] & 3 == 2, g)

            # GPIO input reads: per-line and all, without changing outputs
            g0 = await vm("vm.api('io','io.gpio.get')")
            await rows.nth(2).locator("button", has_text="读").first.click()
            await pg.wait_for_timeout(500)
            g = await vm("vm.api('io','io.gpio.get')")
            check("GPIO per-line read leaves dir/in unchanged", g == g0, (g0, g))
            await card_button(1, "全部读取")
            g = await vm("vm.api('io','io.gpio.get')")
            check("GPIO read-all leaves dir/in unchanged", g == g0, (g0, g))
            gd = await vm("vm.S.io.gpio.dir")
            await card_button(1, "开始轮询")
            await pg.wait_for_timeout(1200)
            check("GPIO polling runs", await vm("vm.S.io.gpioPoll") is True)
            check("GPIO polling does not change direction", await vm("vm.S.io.gpio.dir") == gd)
            await card_button(1, "停止轮询")
            check("GPIO polling stops", await vm("vm.S.io.gpioPoll") is False)

            # interrupt aggregation: all eight are sources; fire one line,
            # the driver's parent thread must clear the source and dispatch it.
            irq = await vm("vm.api('io','io.irq.get')")
            check("interrupt aggregation supported (firmware v2.3+)", irq.get("supported") is True, irq)
            if irq.get("supported"):
                await card_button(2, "启用全部 8 路")
                await card_button(2, "计数归零")
                rows = pg.locator(".tabpane:visible .card").nth(2).locator(".iorow")
                await rows.nth(1).locator("select").select_option("1")
                await pg.wait_for_timeout(900)
                irq = await vm("vm.api('io','io.irq.get')")
                check("per-line edge: GPIO1 rising only",
                      (irq.get("rise", 0) & 2) != 0 and (irq.get("fall", 0) & 2) == 0, irq)
                await rows.nth(0).locator("button", has_text="触发").click()
                await pg.wait_for_timeout(900)
                irq = await vm("vm.api('io','io.irq.get')")
                check("one manual fire -> module total 1", irq.get("total") == 1, irq)
                check("source bit0 was dispatched and cleared",
                      (irq.get("pending", 0) & 1) == 0, irq)
                check("driver dispatched line 0 once",
                      (irq.get("line_count") or [0] * 8)[0] == 1, irq)
                if irq.get("rx_supported"):
                    check("PH6 parent IRQ received the aggregate", irq.get("rx_count", 0) >= 1, irq)
                else:
                    print("SKIP PH6 receive count: no receive line in the DT")
                await card_button(2, "计数归零")
                irq = await vm("vm.api('io','io.irq.get')")
                check("reset clears total and driver counts",
                      irq.get("total") == 0 and not any(irq.get("line_count") or []), irq)
                await card_button(2, "停止聚合")
                irq = await vm("vm.api('io','io.irq.get')")
                check("aggregation stops", irq.get("enabled") is False, irq)

            # PWM: one channel by slider, all four by preset
            rng = pg.locator(".tabpane:visible .card").nth(3).locator("input[type=range]").first
            await rng.fill("200")
            await pg.wait_for_timeout(900)
            p = await vm("vm.api('io','io.pwm.get')")
            check("PWM0 slider 200 -> duty[0]=200", p["duty"][0] == 200, p)
            await card_button(3, "50%")
            p = await vm("vm.api('io','io.pwm.get')")
            check("50% preset -> all four at 128", p["duty"] == [128, 128, 128, 128], p)
            await card_button(3, "0%")
            p = await vm("vm.api('io','io.pwm.get')")
            check("0% preset -> all four off", p["duty"] == [0, 0, 0, 0], p)

            # ADC: read once, then poll for a couple of seconds
            await card_button(4, "读取一次")
            vals = await pg.eval_on_selector_all(".tabpane:visible .card:nth-of-type(5) .stat .v",
                                                 "els => els.map(e => e.textContent.trim())")
            check("ADC shows four raw values", len(vals) == 4 and all(v.isdigit() for v in vals), vals)
            t1 = await vm("vm.S.io.adcAt")
            await card_button(4, "开始轮询")
            await pg.wait_for_timeout(2500)
            t2 = await vm("vm.S.io.adcAt")
            check("ADC polling advances", await vm("vm.S.io.adcPoll") is True and t2 > t1, (t1, t2))
            await card_button(4, "停止轮询")
            check("ADC polling stops", await vm("vm.S.io.adcPoll") is False)

            # BMP280: read once, then poll (skipped when no sensor is attached)
            try:
                r = await vm("vm.api('io','io.bmp280.read')")
                have_bmp = r.get("present") is not False
            except Exception:
                have_bmp = False
                print("SKIP BMP280: no sensor on the downstream bus")
            if have_bmp:
                await card_button(5, "读取一次")
                bv = await pg.eval_on_selector_all(".tabpane:visible .card:nth-of-type(6) .iobmp .stat .v",
                                                   "els => els.map(e => e.textContent.trim())")
                check("BMP280 shows temperature and pressure",
                      len(bv) == 3 and bv[0].endswith("°C") and bv[1].endswith("hPa"), bv)
                check("BMP280 chip 0x58, 15-40 C, 950-1060 hPa",
                      r.get("chip_id") == "0x58" and 15 <= r.get("temperature_c", 0) <= 40
                      and 950 <= r.get("pressure_hpa", 0) <= 1060, r)
                t1 = await vm("vm.S.io.bmp.at")
                await card_button(5, "开始轮询")
                await pg.wait_for_timeout(2500)
                t2 = await vm("vm.S.io.bmp.at")
                check("BMP280 polling advances", await vm("vm.S.io.bmp.poll") is True and t2 > t1, (t1, t2))
                await card_button(5, "停止轮询")
                check("BMP280 polling stops", await vm("vm.S.io.bmp.poll") is False)

            # extension I2C scan: asynchronous, the event updates the chips
            await card_button(6, "i2cdetect")
            await pg.wait_for_timeout(4000)
            sc = await vm("vm.api('io','io.i2c.scan.results')")
            chips = await pg.eval_on_selector_all(".tabpane:visible .card:nth-of-type(7) .ioscan .tag",
                                                  "els => els.map(e => e.textContent.trim())")
            check("scan results are rendered as chips", len(chips) == sc.get("count"), (chips, sc))
            if sc.get("count"):
                check("scan found the BMP280 at 0x77", 0x77 in sc.get("addresses", []), sc)
            else:
                print("SKIP scan address assertion: downstream bus is empty")

            # nothing red left behind
            toast = await pg.text_content("#toast")
            check("no error toast", "err" not in await pg.get_attribute("#toast", "class"), toast)

            # leave the module in its default state
            await vm("vm.api('io','io.irq.set',{enabled:0})")
            await vm("vm.api('io','io.gpio.set',{dir:0})")
            await vm("vm.api('io','io.pwm.set',{duty:0})")

        await pg.screenshot(path="/tmp/io-tab.png", full_page=False)
        real = [e for e in errs if not any(k in e for k in ("404", "Failed to load resource", "net::ERR",
                                                              "io.bmp280.read", "409 (Conflict)"))]
        check("no page errors", not real, real[:3])
        await b.close()

    bad = [n for n, ok in out if not ok]
    print("\n==== %d checks, %d failed ====" % (len(out), len(bad)), bad)
    return 1 if bad else 0


sys.exit(asyncio.run(main()))
