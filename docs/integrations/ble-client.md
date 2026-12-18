# BLE client

`regoggles_ble` connects to the device over Bluetooth Low Energy and exposes
the same object/method API as HTTP. It uses `bleak` for GATT access.

## Install

```bash
pip install sdk/python/regoggles_ble
```

## Connect and call

```python
import asyncio
from regoggles_ble import BleClient

async def main():
    c = await BleClient.discover()
    async with c:
        info = await c.system.info()
        print(info)

        c.on_event = lambda name, data: print(name, data)
        await c.events_start(["capture.*", "bt.*"])

asyncio.run(main())
```

The client finds a nearby `reGoggles-*` advertisement. If BlueZ does not
resolve the name of an already bonded device, pass its address explicitly.

## Limits

- Calls use the same object/method model as HTTP; namespace methods are
  awaitable. Namespaces cover `system`, `camera`, `wifi`, `sensor`, `audio`,
  `input`, `capture`, `files`, `log`, `ota`, `bt`, `auth`, `discovery`, and
  `api`. The method prefix is added automatically and an underscore stands for
  a dot (`c.system.info()`, `c.wifi.sta_connect(...)`); objects without a
  namespace (`tof`, `io`) use `await c.call_async(object, method, args)` or
  the synchronous `c.call(...)`.
- Only one request may be in flight at a time.
- Responses and events larger than 508 bytes are reassembled from fragmented
  notifications automatically.
- The paired BLE link is encrypted; calls over it are treated as
  administrator calls and do not require `auth.login`.
- File download/export and firmware upload are not supported over BLE; use
  Wi-Fi or USB.
- `imu.samples` events are not sent over BLE.
- Event subscriptions belong to the current link and survive reconnects;
  events emitted while disconnected are not replayed.

The wire format is documented in [BLE](/api/ble-protocol). The HTTP
client is documented under [Python SDK](/integrations/python-sdk).
