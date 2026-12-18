# Python SDK

The Python client wraps the object/method API, so callers do not need to
construct JSON envelopes by hand. Two packages are provided:

| Package | Install from checkout | Transport |
| --- | --- | --- |
| `regoggles` | `pip install packages/regoggles` | On-device ubus, or HTTP `/v1/call` + WebSocket `/v1/events` |
| `regoggles_ble` | `pip install sdk/python/regoggles_ble` | Bluetooth Low Energy transparent pipe |

Both packages speak the same object/method API, but their Python helpers are
not identical. On the device, `Client()` uses the local ubus socket. On a
host, pass the device address; `discover()` is available over HTTP.

## HTTP and WebSocket

```python
from regoggles import Client

c = Client(host="<device>")
c.login("root", "<password>")

info = c.system.sys_info()
print(info["model"], info["fw_version"])

for ev in c.events("capture.*,camera.*"):
    print(ev["event"], ev["data"])
```

Namespace methods map directly to API objects and methods:
`c.system.sys_info()` calls `regoggles.system / sys.info`, and
`c.capture.capture_status()` calls `regoggles.capture / capture.status`.
Method names use underscores in place of dots: the Wi-Fi object is
`c.network` (`c.network.wifi_status()`), and multi-part names use one
underscore per dot (`c.system.sys_versions_repair()`).

The HTTP client provides namespace properties for `camera`, `tof`, `auth`,
`audio`, `sensor`, `input`, `system`, `network`, `ota`, `bt`, `discovery`,
`capture`, `files`, `log`, and `api`. There is no `io` namespace; call
`regoggles.io` methods through `c.call(object, method, args)`, for example
`c.call("regoggles.io", "io.status", {})`. The on-device ubus transport does
not implement `discover()`; over HTTP it returns the `api.manifest` result.

## Bluetooth

For the BLE transport, use `regoggles_ble`:

```python
from regoggles_ble import BleClient

c = await BleClient.discover()
async with c:
    print(await c.system.info())
```

The BLE client's namespace properties are `system`, `camera`, `wifi`,
`sensor`, `audio`, `input`, `capture`, `files`, `log`, `ota`, `bt`, `auth`,
`discovery`, and `api`; they are awaitable. The method prefix is added
automatically and a single underscore marks a dot, so `await c.system.info()`
calls `sys.info` and `await c.wifi.sta_connect(ssid=..., psk=...)` calls
`wifi.sta.connect`. Chained attributes such as `c.wifi.sta.connect` do not
work. `regoggles.tof` and `regoggles.io` are not wrapped as namespaces; call
them with `await c.call_async("regoggles.tof", "tof.status", {})` or the
synchronous `c.call(...)`.

Connection and event behavior are documented under
[BLE client](/integrations/ble-client) and
[BLE](/api/ble-protocol).

## Examples

The scripts under `sdk/python/examples/` can be run directly:

| Example | Transport | Shows |
| --- | --- | --- |
| `http_tour.py` | HTTP | Login, status calls, capture/files/API namespaces |
| `http_events.py` | HTTP | Event streaming with a filter |
| `ble_tour.py` | BLE | Discovery, connection, and calls |
| `ble_events.py` | BLE | Starting and stopping event delivery |
| `ble_capture.py` | BLE | Starting a capture and following state events |

See [Examples](/integrations/examples) for usage notes and
[API](/api/) for the complete method surface.
