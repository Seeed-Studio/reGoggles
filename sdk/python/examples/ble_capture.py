#!/usr/bin/env python3
"""A capture session over Bluetooth, followed through capture.state events.

    python3 ble_capture.py [address]
"""
import asyncio
import sys
import time
from regoggles_ble import BleClient


async def main(addr: str | None) -> int:
    c = await BleClient.discover() if addr is None else BleClient(addr)
    async with c:
        t0 = time.monotonic()
        c.on_event = lambda name, data: print("%6.1fs %-18s %s" % (time.monotonic() - t0, name, str(data)[:100]) \
            ) if name != "sys.stats" else None
        await c.events_start(["capture.state", "camera.record.*"])
        cams = [x["id"] for x in (await c.camera.list()).get("cameras", []) if x.get("present")]
        if not cams:
            print("no camera present")
            return 1
        types = ["video%s" % cams[0], "audio", "imu0"]
        r = await c.capture.start(types=types, duration_s=4)
        print("capture.start:", r)
        closed = await c.wait_event(lambda e: e["event"] == "capture.state" and not e["data"].get("active"), timeout=30)
        print("session closed:", closed and closed["data"].get("state"), closed and closed["data"].get("id"))
        await c.events_stop()
        for rec in (await c.files.list(limit=3)).get("recordings", []):
            print("recording:", rec.get("id"), rec.get("types"), rec.get("duration_s"), "s")
    return 0


if __name__ == "__main__":
    sys.exit(asyncio.run(main(sys.argv[1] if len(sys.argv) > 1 else None)))
