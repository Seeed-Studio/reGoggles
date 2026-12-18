# regoggles_ble — the glasses over Bluetooth

`BleClient` talks to the glasses' BLE transparent pipe (service `0xFF11`, write
`0xFF13`, notify `0xFF12`) and exposes **the same `/v1/call` methods** as HTTP,
plus pushed events. bleak does the GATT; Linux, macOS and Windows hosts work.
Phones pair with the glasses once (Just Works) — the bond also makes them a
Bluetooth headset (A2DP/HFP).

```bash
pip install sdk/python/regoggles_ble        # from a checkout of this repository
```

```python
import asyncio
from regoggles_ble import BleClient, BleError

async def main():
    c = await BleClient.discover()            # nearest reGoggles-* advertisement
    async with c:                             # connect() retries until the GATT table is real
        print(await c.system.info())          # the method's result, unwrapped
        c.on_event = lambda name, data: print("event", name)
        await c.events_start(["capture.*", "bt.*"])
        r = await c.capture.start(types=["video0"], duration_s=4)
        ev = await c.wait_event(lambda e: e["event"] == "capture.state"
                                and not e["data"]["active"], timeout=20)
        print("session closed:", ev and ev["data"]["state"])
        await c.events_stop()

asyncio.run(main())
```

What to know:

- Namespace sugar is **awaitable**: `await c.system.info()` → `regoggles.system / sys.info`
  (underscores become dots: `c.bt.pairing_open` → `bt.pairing.open`).
  `call_async(obj, method, args)` returns the method's result (what HTTP puts under
  `result`); a reply with `code != 0` raises `BleError` (`.status` = the HTTP status,
  `.error`, `.message`). The low-level `request_async` still returns the raw
  `{id, code, result|r, status?, error?, msg?}` envelope.
- **One request in flight at a time** (`request_async` serializes). Replies over 508 bytes
  arrive as `{"id","seq","total","d"}` base64 fragments and are reassembled for you.
- Events: `events_start(filter)` → `{"event": name, "data": {...}}` through `on_event(name, data)`
  and the `client.events` deque; `wait_event(pred, timeout)` waits for one. `imu.samples` is
  never sent over BLE. The subscription belongs to the link and survives a reconnect.
- No login over BLE (the link is encrypted by pairing; calls count as admin).
- Not over BLE: file download/export and firmware upload (Wi-Fi/USB only).
- `BleClient.discover()` needs the device to be advertising; a host that is already bonded
  may not resolve its name (BlueZ) — pass the address instead: `BleClient("01:02:03:04:05:5D")`.

Examples: `sdk/python/examples/ble_tour.py`, `ble_events.py`, `ble_capture.py`.
