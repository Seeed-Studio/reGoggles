#!/usr/bin/env python3
"""Pushed events over Bluetooth: bt.events {on, filter} → {"event","data"} on FF12.

    python3 ble_events.py [address]        # prints 20 s of events
"""
import asyncio
import sys
import time
from regoggles_ble import BleClient


async def main(addr: str | None) -> int:
    c = await BleClient.discover() if addr is None else BleClient(addr)
    async with c:
        c.on_event = lambda name, data: print("%7.1fs  %-26s %s" % (time.monotonic() - t0, name, str(data)[:90]))
        r = await c.events_start(["capture.*", "camera.*", "bt.*", "wifi.*", "sys.stats"])
        print("subscribed:", r)
        t0 = time.monotonic()
        await c.bt.pairing_open(window_s=3)             # bt.state: open, then expired
        await asyncio.sleep(20)
        await c.events_stop()
        st = await c.bt.status()
        print("bridge events:", (st.get("bridge") or {}).get("events"))
    return 0


if __name__ == "__main__":
    sys.exit(asyncio.run(main(sys.argv[1] if len(sys.argv) > 1 else None)))
