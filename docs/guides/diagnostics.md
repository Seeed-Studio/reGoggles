# Diagnostics

## Health

| API | Use |
| --- | --- |
| `sys.info` | Model, firmware version, build stamp, boot slot, uptime, clock state |
| `sys.versions` | Compare image, installed packages, running services, kernel modules, and companion firmware |
| `sys.health`, `sys.temp`, `sys.thermal` | Thermal policy, thresholds, and health levels |
| `sys.stats` | CPU, load, memory, storage, network, and uptime snapshot |
| `sys.peripherals`, `sys.modules` | Camera, IMU, ToF, companion, and expansion-slot presence |

`sys.versions` provides a whole-device consistency check. Its `problems` list
and `consistent` flag show whether the running system still matches the
firmware image.

```bash
curl -s -X POST http://<device>/v1/call \
  -H 'Authorization: Bearer <token>' \
  -H 'Content-Type: application/json' \
  -d '{"object":"regoggles.system","method":"sys.versions","args":{}}'
```

## Temperature and thermal policy

`sys.temp` reports the CPU and sensor temperatures with warning and critical
thresholds. `sys.thermal` reports the current policy level, the thresholds in
effect, and recent history; a `sys.thermal` event is emitted on every level
change and when the limits change.

| Level | Name | Device behaviour |
| --- | --- | --- |
| 0 | `ok` | Nothing is limited |
| 1 | `limited` | Video bitrate is capped and non-USB downloads are paced; Wi-Fi TX power is capped only when `txpower_dbm` is set |
| 2 | `no_stream` | Streams stop and may not start; a recording continues without preview |
| 3 | `no_capture` | Capture sessions end and may not start |
| 4 | `shutdown` | Instantaneous reading at or above `t3 + 5 °C` held for the enter delay: both indicators flash fast for 3 s, then the board powers off unless the reading drops strictly below `t3 + 5 °C − hysteresis` in time |

Defaults are `t1 = 65 °C`, `t2 = 70 °C`, `t3 = 75 °C` on the CPU zone with
5 °C hysteresis, a 5 s enter delay, a 30 s exit delay, and a 30 s averaging
window for levels 1–3. Levels 1–3 compare the averaged reading and leave one
level at a time after the exit delay. Level 4 uses the instantaneous reading
and is entered only after the reading has stayed at or above `t3 + 5 °C`
(80 °C by default) for the enter delay, so briefly touching 80 °C does not
start the shutdown. Once in level 4, the indicators flash fast for 3 s and
the board then powers off; if the instantaneous reading drops strictly below
`t3 + 5 °C − hysteresis` (75 °C by default) during the countdown, the level is
left and the shutdown is cancelled immediately, without waiting for the exit
delay. Level 1 limits default to a 2 Mbps video bitrate cap and 1 MB/s for
downloads from non-USB clients; `txpower_dbm` defaults to 0, which leaves
Wi-Fi transmit power on automatic. Independently of the policy thresholds, the
kernel clamps the CPUs from 70 °C and powers off at 85 °C.

::: warning Do not disable or override thermal control
The device is fanless. Disabling the thermal policy
(`sys.thermal.set` with `enabled: false`) skips level evaluation and removes
the user-space protection — the bitrate and download limits, the stream and
capture stops, and the 3 s shutdown warning. The kernel's CPU frequency clamp
from 70 °C and critical power-off at 85 °C remain in force, but they are a
last resort and do not stop the camera pipeline from heating the board.
Continuous full-rate capture and streaming will drive the SoC past its safe
operating range, which can overheat the board and the enclosure, cause
thermal shutdowns or instability, and is outside the supported operating
envelope — especially while the device is worn.

Do not raise the thresholds or force streams and capture to restart after a
thermal stop either. Raising the thresholds keeps the policy running, but
delays its protection and raises the temperature at which each level acts
(for example, raising `t3` moves the level 4 shutdown threshold `t3 + 5 °C`
with it). Forcing a restart bypasses a stop the policy has ordered. Both add
thermal risk. Let the policy do its job: when `sys.thermal` reaches level 2
or 3, stop the stream or capture and wait until it returns to level 0 before
starting again. `sys.thermal.set` is for diagnostics and bench work only.
:::

## Logs

`log.list` and `log.tail` read device logs. A support bundle can be exported
through `/v1/log/bundle` and attached to a device issue report.

```bash
curl -s -H 'Authorization: Bearer <token>' \
  http://<device>/v1/log/bundle -o support.zip
```

`files.storage` reports available space and the thresholds used by capture.
Check it before long recordings or after a storage-related error from
`capture.start`.

## Events

Subscribe to `/v1/events` with filters such as:

- `sys.stats` — periodic resource snapshot
- `capture.state`, `camera.state`, `audio.state` — subsystem state changes
- `ota.progress` — update progress
- `wifi.*`, `bt.*` — connectivity changes

HTTP failure codes are listed under [Errors](/api/errors). Object methods are
documented under the [system API](/api/objects/system) and
[log API](/api/objects/log).
