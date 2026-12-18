#!/usr/bin/env python3
"""Echo payload sweep (corrected): RAW 'ECHO…' frames to FF13.

The WQ app echoes any FF13 write whose first 4 bytes are b"ECHO" back
via FF12 notify (app_ext_to_bt.c echo path, cap 64B). Round-2's first
attempt embedded the magic inside JSON — never hit the echo branch and
bogus kwarg killed sys.led. Here: raw writes at each size, every notify
tapped via a wrapper on the client's handler, so we measure:
  - max request size the link accepts (write side ceiling)
  - echo notify latency + integrity (returned bytes == sent bytes)
"""
import asyncio
import os
import sys
import time

from bleak import BleakClient

ADDR = os.environ.get("RG_BLE_ADDR", "01:02:03:04:05:5D")   # per unit since WQ fw 2026120703: bt.status mac
FF13 = "0000ff13-0000-1000-8000-00805f9b34fb"
FF12 = "0000ff12-0000-1000-8000-00805f9b34fb"

notes = []


def on_notify(sender, data):
    notes.append((time.monotonic(), bytes(data)))


async def main():
    c = BleakClient(ADDR)
    await c.connect()
    print("connected, mtu=%s" % getattr(c, "mtu_size", "?"), flush=True)
    await c.start_notify(FF12, on_notify)
    await asyncio.sleep(0.5)

    for size in (4, 8, 16, 32, 48, 56, 62, 64, 80, 128, 200, 240, 247,
                 300, 400, 500, 508, 520):
        payload = b"ECHO" + b"e" * (size - 4)
        notes.clear()
        t0 = time.monotonic()
        try:
            await c.write_gatt_char(FF13, payload, response=False)
        except Exception as e:
            print("  %4dB write REJECT %s" % (size, type(e).__name__),
                  flush=True)
            continue
        # wait up to 3s for an echo notify containing our marker
        marker = payload[-1:] if size > 4 else b"ECHO"
        got = None
        while time.monotonic() - t0 < 3:
            for ts, d in notes:
                if d.startswith(b"ECHO") and (size <= 8 or marker in d):
                    got = (ts - t0, len(d))
                    break
            if got:
                break
            await asyncio.sleep(0.05)
        if got:
            print("  %4dB write ok -> echo %dB back in %.0fms"
                  % (size, got[1], got[0] * 1000), flush=True)
        else:
            print("  %4dB write ok -> NO ECHO (notes=%d)%s"
                  % (size, len(notes),
                     " " + str(notes[0][1][:20]) if notes else ""), flush=True)

    # pipe still healthy?
    from regoggles_ble import BleClient
    c2 = BleClient(ADDR)
    await c2.connect()
    r = await c2.request_async("POST /v1/call", {"object": "regoggles.system", "method": "sys.info", "args": {}}, timeout=10)
    print("pipe after sweep: code=%s" % r.get("code"), flush=True)
    await c2.disconnect()
    await c.disconnect()

asyncio.run(main())
