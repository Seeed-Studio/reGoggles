# regoggles.bt

Bluetooth pairing, connection state, advertising, companion status, and event
subscriptions over the BLE control pipe.

## Methods

| Method | Purpose |
| --- | --- |
| `bt.status` | Pairing window, link state, peer, battery value, companion status, and bridge counters |
| `bt.pairing.open` | Open or extend the pairing window, or close it immediately |
| `bt.devices.forget` | Forget all paired devices and revoke paired-host tokens |
| `bt.adv` | Turn advertising on or off |
| `bt.name.set` / `bt.name.reset` | Set or reset the advertised Bluetooth name |
| `bt.classic_visibility` | Set classic Bluetooth visibility |
| `bt.battery.set` / `bt.battery.get` | Set or read the advertised battery level |
| `bt.events` | Subscribe to or unsubscribe from events over the BLE pipe |

## Pairing

When no device is paired, the pairing window opens automatically. When a
device is already paired, call `bt.pairing.open` with `window_s` from 1 to 255
seconds (default 120); `0` closes the window immediately. The window closes
after a successful pairing or when the timer expires.

The paired BLE link is encrypted. Calls over it are treated as administrator
calls and do not require `auth.login`. `bt.devices.forget` requires
`confirm: true` in production flows and also revokes persistent tokens issued
with `auth.token.issue`.

Use `bt.events` to subscribe to events over BLE. High-rate `imu.samples` events
are excluded. File transfer and firmware upload use Wi-Fi or USB rather than
BLE.

## Events and errors

Pairing-window and connection changes emit `bt.state` with the same payload as
`bt.status`. A BLE event subscription belongs to the current link and is not
replayed across disconnects.

- `400 E_INVAL`: invalid `window_s` or malformed argument.
- `403 E_PERM`: `bt.devices.forget` with confirmation by a non-admin caller.
- `409 E_STATE`: the companion rejected the requested window transition.
- `501 E_NOT_SUPPORTED`: the hardware or firmware does not support the action.

Example:

```json
{"object":"regoggles.bt","method":"bt.pairing.open","args":{"window_s":120}}
```

See [BLE](/api/ble-protocol) and
[Connectivity](/guides/network-and-bluetooth).
