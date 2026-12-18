# regoggles.system

Device identity, health, thermal policy, time, LEDs, USB mode, expansion
power, recovery, and version consistency.

## Methods

| Method | Purpose |
| --- | --- |
| `sys.info` | Model, serial number, firmware version, build stamp, boot slot, uptime, clock state, and time anchor |
| `sys.versions` | Compare the image, installed packages, running services, kernel modules, and module firmware |
| `sys.temp` | CPU and sensor temperatures with warning/critical thresholds |
| `sys.health` | Overall health level and resource items |
| `sys.thermal` | Thermal policy state, thresholds, active limits, and recent history |
| `sys.thermal.set` | Change thermal thresholds or limits |
| `sys.stats` | CPU, load, memory, storage, network, and uptime snapshot |
| `sys.peripherals` | Detected cameras, IMUs, companion chip, expansion modules, Wi-Fi, and ToF |
| `sys.modules` | Expansion-slot presence, power, and state |
| `sys.module.power` | Set an expansion slot to `off`, `on`, or `auto` |
| `sys.time.set` | Set wall-clock time or synchronize it from network time |
| `sys.led.list` | List controllable LEDs and current state |
| `sys.led.set` | Set LED state, brightness, or automatic behavior |
| `sys.led.config` | Configure default LED brightness values |
| `sys.ssh` | Query or enable SSH access |
| `sys.usb.mode` | Query or change the USB NCM network and adb debugging state |
| `sys.config` | Set a runtime configuration key; values are not persisted |
| `sys.reboot` | Reboot normally or enter USB flashing mode with `efex` |
| `sys.poweroff` | Graceful shutdown |
| `sys.factory.reset` | Plan or execute a factory reset |
| `sys.versions.repair` | Plan or repair files that do not match the image |

## Behavior

`sys.info` returns identity, firmware version, boot slot, uptime, clock state,
and the current time anchor. Video, audio, and IMU timestamps use the
`CLOCK_BOOTTIME` monotonic clock, which the anchor converts to wall time
directly. ToF timestamps use `CLOCK_MONOTONIC` (see
[.rgtof](/reference/formats/rgtof)); the anchor applies to them directly only
if the device has not suspended since boot or the accumulated suspend offset
has been compensated.

`sys.versions` compares image, packages, running services, kernel modules, and
module firmware. The response carries `consistent` and `problems`. If a live
system diverges from the image, `sys.versions.repair` can restore mismatched
files without erasing user data.

`sys.thermal` exposes the thermal policy and its active limits. State changes
emit `sys.thermal`. Operations blocked by the policy return `409 E_STATE` with
`reason: "thermal"`.

`sys.thermal.set` changes the thresholds and limits (`t1`, `t2`, `t3`,
`hysteresis`, `enter_s`, `exit_s`, `bitrate`, `txpower_dbm`,
`down_bytes_per_s`, `enabled`, `avg_s`). It is intended for diagnostics and
bench work only — see the warning below.

::: danger Do not disable or bypass thermal protection
reGoggles is a fanless, head-worn device. The thermal policy in `sysd` is the
first line of protection against overheating:

- level 1 (`limited`) — video bitrate is capped and non-USB downloads are paced; Wi-Fi TX power is capped when `txpower_dbm` is set;
- level 2 (`no_stream`) — streams stop and cannot start;
- level 3 (`no_capture`) — capture sessions end and cannot start;
- level 4 (`shutdown`) — uses the instantaneous reading: after it stays at or above `t3 + 5 °C` (80 °C by default) for `enter_s`, both indicators flash fast for 3 s and the board powers off; if it drops strictly below `t3 + 5 °C − hysteresis` (75 °C by default), the level is left and the shutdown is cancelled immediately without waiting for `exit_s`.

Disabling the policy (`sys.thermal.set` with `enabled: false`) skips level
evaluation and removes this user-space protection, leaving only the kernel's
CPU frequency clamp and critical power-off. That lets the SoC and camera
pipeline keep running and can overheat the board and enclosure, cause thermal
shutdowns or instability, and is outside the supported operating envelope —
especially while the device is being worn.

Raising the thresholds keeps the policy running, but delays its protection
and raises the temperature at which each level acts (for example, raising
`t3` moves the level 4 shutdown threshold `t3 + 5 °C` with it). Forcing
streams or capture to restart after a thermal stop bypasses a stop the policy
ordered. Both add thermal risk. Keep the policy enabled and let it stop the
stream or capture; wait for `sys.thermal` to return to level 0 before starting
again.
:::

The USB port exposes a CDC NCM network at `192.168.9.1` with the host at
`192.168.9.2`. adb debugging runs alongside the network by default.
`sys.usb.mode` accepts `adb` (boolean), `ip`, and `host_ip`; `adb: false`
turns adb off while the USB network stays up. The setting persists across
reboots, and a factory reset restores adb. Changes re-enumerate the USB gadget
asynchronously.

Expansion-slot power is controlled with `sys.module.power`. Expansion modules
are hot-pluggable and are reported by `sys.modules` and `sys.peripherals`.
`sys.factory.reset` without `confirm` returns a plan; with `confirm: true` it
clears user data, the overlay, and account/BLE state.

## Examples

```json
{"object":"regoggles.system","method":"sys.health","args":{}}
```

```json
{"object":"regoggles.system","method":"sys.versions","args":{}}
```

## See also

- [Diagnostics](/guides/diagnostics)
- [Flash](/start/flash-and-first-boot)
- [Expansion](/reference/hardware/expansion-io)
