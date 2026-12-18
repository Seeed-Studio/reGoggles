# Events

Subscribe to `WebSocket /v1/events` for state changes and operation progress:

```text
ws://<device>/v1/events?filter=capture.*,camera.*&token=<token>
```

The `filter` query parameter accepts comma-separated event names and prefix
wildcards. Without a filter, the default event set is delivered.

Each message is a JSON object:

```json
{"event": "camera.state", "data": {"running": true, "cams": []}}
```

## Behavior

- State events carry the complete new state, matching the object's `status`
  method.
- Events emitted while a client is disconnected are not replayed. After a
  reconnect, call the relevant `X.status` methods once.
- The server sends a ping when the connection is idle; the client should reply
  with a pong.
- High-rate `imu.samples` are only delivered over WebSocket and are excluded
  from Bluetooth event subscriptions.

Events fall into three groups: complete state snapshots (`*.state`),
operation progress (`ota.progress`, `wifi.scan.done`, and similar events), and
sample streams (`imu.samples`, `tof.samples`). State snapshots replace the
object's `status` response; progress and sample events are not snapshots.

## Client flow

1. Fetch the current status for each object you need.
2. Open `/v1/events` with a filter limited to those object families.
3. Apply each `*.state` event as a full replacement.
4. Keep the returned operation id to match progress events to the request that
   started the work.
5. After a reconnect, repeat the status fetch before applying new events.

## Families

| Event | Emitted when |
| --- | --- |
| `capture.state` | A capture session changes state |
| `camera.state`, `camera.stream.up`, `camera.stream.down`, `camera.photo.done` | Camera stream or photo state changes |
| `camera.record.start`, `camera.record.stop`, `camera.record.error` | A low-level camera recording starts, stops, or fails |
| `audio.state` | Audio recording/playback state changes |
| `audio.arbitration` | Audio source arbitration changes state |
| `wifi.connected`, `wifi.connect_failed`, `wifi.disconnected`, `wifi.scan.done`, `wifi.radio` | Wi-Fi connection, scan, or radio state changes |
| `bt.state` | Bluetooth pairing or connection state changes |
| `ota.progress` | A firmware update reports progress |
| `sys.stats` | Periodic CPU, load, memory, and CPU-temperature snapshot |
| `sys.thermal` | The thermal policy level or active limits change |
| `sys.health` | A health item changes level |
| `sys.led.config` | LED default brightness configuration changes |
| `sys.module.1`, `sys.module.2` | Expansion slot insertion, removal, or power state changes |
| `sys.factory.reset` | A factory reset reports a stage |
| `sys.name` | The device name changes |
| `sys.stream` | Stream height caps for non-USB clients change |
| `sys.poweroff` | A graceful or thermal shutdown starts |
| `power.status` | The device announces its power state at boot |
| `imu.samples` | Live IMU samples |
| `imu.live` | An IMU live stream starts or stops |
| `sensor.imu.tap`, `sensor.imu.freefall`, `sensor.imu.orientation` | IMU event detection triggers |
| `sensor.sync.lost` | The camera-frame sync ring overflows |
| `tof.state`, `tof.samples` | ToF stream state or summary samples |
| `io.scan.done` | An I/O expansion I2C scan finishes |
| `input.key.<code>` | A physical key event |
| `ws.overflow`, `ble.overflow` | An event queue overflowed and `dropped` events were discarded |

The `sys.stats` event carries `cpu_pct`, `load`, the memory fields, and
`cpu_temp_c` (omitted if the `sys.temp` call fails for that tick). Call the
`sys.stats` method for the complete snapshot, which also includes `storage`,
`net`, and `uptime_s`.

Individual object pages list their specific events. Bluetooth hosts subscribe
with `bt.events {on: true, filter: [...]}` as described in the
[BLE](/api/ble-protocol).
