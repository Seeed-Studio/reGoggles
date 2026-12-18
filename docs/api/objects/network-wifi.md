# regoggles.network.wifi

Wi-Fi station and hotspot control. The device can join an existing network or
run an access point, but the two modes are mutually exclusive. This object's
methods use the `wifi.*` namespace.

The Wi-Fi radio is 2.4 GHz only. 5 GHz networks are not visible to scans, cannot
be joined, and cannot be served by the hotspot.

## Methods

| Method | Purpose |
| --- | --- |
| `wifi.status` | Current mode, SSID, BSSID, IP address, RSSI, and radio state |
| `wifi.radio` | Query, enable, or disable the radio with an optional restore timer |
| `wifi.scan` | Start an asynchronous scan |
| `wifi.scan.results` | Return the latest scan result list |
| `wifi.sta.connect` | Connect to an SSID (and optional PSK) |
| `wifi.sta.disconnect` | Disconnect the current station connection |
| `wifi.sta.list` | List saved networks |
| `wifi.sta.save` | Save a network without connecting |
| `wifi.sta.forget` | Forget a saved network |
| `wifi.sta.restore` | Reconnect to a saved network |
| `wifi.ap.start` | Start a hotspot with optional SSID and PSK (2.4 GHz only) |
| `wifi.ap.stop` | Stop the hotspot |

## Behavior

Scanning and connection use the accepted/event model. `wifi.scan` returns
immediately and `wifi.scan.done` reports the result; `wifi.scan.results`
returns the cached list at any time. `wifi.sta.connect` and
`wifi.sta.restore` report completion through `wifi.connected` or
`wifi.connect_failed`.

`wifi.radio` can disable the radio with an optional restore timer. Saved
networks survive reboots and can be managed with `wifi.sta.list`,
`wifi.sta.save`, `wifi.sta.forget`, and `wifi.sta.restore`. Starting a hotspot
while connected to a router switches modes; starting a station connection
while a hotspot is active stops the hotspot first.

Events: `wifi.connected`, `wifi.connect_failed`, `wifi.disconnected`,
`wifi.scan.done`, and `wifi.radio`.

## Errors

- `400 E_INVAL`: invalid SSID, band, or radio argument.
- `404 E_NOENT`: saved network does not exist.
- `409 E_STATE`: a scan or connection is already running, or the requested
  mode conflicts with the active state.

See [Connectivity](/guides/network-and-bluetooth).
