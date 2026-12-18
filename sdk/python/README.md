# reGoggles Python SDK

Two packages, one API: every method of the device is one call away, over
Wi-Fi or over Bluetooth. What the methods are is in the developer docs
(`docs/api/`); the quick starts and examples are in `docs/integrations/python-sdk.md`.

| Package | Install | Transport | Use it when |
|---|---|---|---|
| `packages/regoggles` (`import regoggles`) | `pip install packages/regoggles` | on-device ubus socket, or HTTP `/v1/call` + WebSocket `/v1/events` from a host | scripts running on the glasses, host tools over Wi-Fi, unit tests with `MockTransport` |
| `sdk/python/regoggles_ble` (`import regoggles_ble`) | `pip install sdk/python/regoggles_ble` | Bluetooth transparent pipe (bleak) | no Wi-Fi path: the phone model, a laptop next to the glasses |

Both are thin: `c.system.sys_info()` (HTTP/ubus) and `await c.system.info()` (BLE)
are the same `regoggles.system / sys.info`; events are the same
`{"event", "data"}` envelopes on WebSocket and on BLE (`bt.events`).

Examples live in `sdk/python/examples/`:

| Example | Transport | Shows |
|---|---|---|
| `http_tour.py` | HTTP | login, status calls, capture/files/api namespaces, manifest |
| `http_events.py` | HTTP | the event stream (`c.events(filter)`) |
| `ble_tour.py` | BLE | discover/connect, the same calls over the pipe |
| `ble_events.py` | BLE | `events_start(filter)` → pushed events, `events_stop()` |
| `ble_capture.py` | BLE | a capture session followed through `capture.state` events, then the file list |

On the glasses themselves the same client is preinstalled
(`from regoggles import Client; Client()` talks ubus directly — see
`/usr/share/regoggles/examples/`).
