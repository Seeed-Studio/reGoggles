#!/usr/bin/env python3
"""The 60-second tour over Bluetooth: nearest reGoggles-*, the same calls as HTTP.

    python3 ble_tour.py            # or: python3 ble_tour.py 01:02:03:04:05:5D
"""
import asyncio
import sys
from regoggles_ble import BleClient


async def main(addr: str | None) -> int:
    c = await BleClient.discover() if addr is None else BleClient(addr)
    async with c:
        info = await c.system.info()
        print("device :", info.get("model"), "| fw", info.get("fw_version"), "| uptime", info.get("uptime_s"), "s")
        bt = await c.bt.status()
        print("bt     : paired", bt.get("paired"), "| connection", bt.get("conn_state"),
              "| pipe events", (bt.get("bridge") or {}).get("events", {}).get("on"))
        files = await c.files.list(limit=3)
        print("files  :", files.get("total"), "recordings;", [r.get("id") for r in files.get("recordings", [])])
        m = await c.api.manifest()
        print("api    :", m.get("api_version"), "|", len((m.get("api") or {}).get("objects", {})), "objects")
    return 0


if __name__ == "__main__":
    sys.exit(asyncio.run(main(sys.argv[1] if len(sys.argv) > 1 else None)))
