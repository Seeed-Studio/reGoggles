# Debugging

Start with the device's status and version APIs. They usually identify the
subsystem boundary before lower-level logs are needed.

## Checks

| Question | API |
| --- | --- |
| Which firmware and build is running? | `sys.info`, `sys.versions` |
| Is a hardware module present? | `sys.peripherals`, `camera.list`, `sensor.list`, `tof.status`, `sys.modules` |
| Is the device healthy? | `sys.health`, `sys.temp`, `sys.thermal`, `sys.stats` |
| Is storage available? | `files.storage` |
| Is a session active or interrupted? | `capture.status` |
| What changed recently? | `log.list`, `log.tail`, `/v1/events` |

`sys.versions` reports image, package, running-service, kernel-module, and
module-firmware consistency. Its problems list is usually the fastest way to
detect a mismatched or partially updated system.

## Events

Subscribe to the event stream with a narrow filter:

```text
WS /v1/events?filter=capture.*,camera.*,wifi.*,ota.*
```

Each state event contains the full new state. After a reconnect, fetch the
corresponding status method once.

## Capture failures

1. Read `capture.status` and check `state`, `error`, and `reason`.
2. Check each requested source with `camera.list`, `sensor.list`, or
   `tof.status`.
3. Check free storage and the capture reserve threshold with `files.storage`.
4. Check `sys.health`, `sys.temp`, and `sys.thermal` when a capture is blocked
   by temperature policy.
5. Subscribe to `capture.*`, `camera.*`, `audio.*`, and `sensor.*` events to
   see which track changes state first.

For an interrupted session, inspect `session.json` for the track error and use
`files.list` to confirm which files were finalized. Files still in progress
are not listed until their `.part` suffix is removed.

## Build

If `./setup.sh` reports that a patch applies neither forward nor reverse, the
SDK base is not in the expected state. Start from the pinned vendor checkout,
apply the vendor patches, and rerun the overlay build. Do not hand-edit the
SDK to bypass the check.

See [Diagnostics](/guides/diagnostics) and [Errors](/api/errors) for
user-facing troubleshooting.
