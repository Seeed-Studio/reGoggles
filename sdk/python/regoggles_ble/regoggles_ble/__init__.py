"""reGoggles BLE SDK — control the device over the WQ7036 transparent pipe.

The WQ7036 owns the BLE radio (service FF11, char FF13 write / FF12
notify). JSON lines ride the pipe: {"m":"POST /v1/call","p":<the /v1/call body>,"id":<n>}
out, {id,code,result,...} back — the same envelope as HTTP, nothing else.
This SDK wraps bleak (Linux/macOS/Windows) with the same namespace sugar as
the wired regoggles SDK.

    from regoggles_ble import BleClient
    import asyncio
    c = await BleClient.discover()     # find the nearest reGoggles-* device
    await c.connect()
    await c.system.info()              # → {"model":"reGoggles",...}
    await c.system.led.set(state="on", name="wq:white")
    await c.wifi.scan.results()        # the cached scan list, like the phone model
    await c.call_async("regoggles.sensor", "sensor.imu.read")   # generic passthrough
    await c.disconnect()
"""
from .client import BleClient, BleError

__all__ = ["BleClient", "BleError"]
__version__ = "0.1.0"
