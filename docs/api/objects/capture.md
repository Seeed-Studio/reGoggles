# regoggles.capture

A capture session records selected tracks into one directory, timestamped on
the session's monotonic clocks. This object owns the session state machine, starts and stops the tracks
in order, writes `session.json`, and emits `capture.state` events.

## Methods

| Method | Purpose |
| --- | --- |
| `capture.start` | Start a session with selected tracks and options |
| `capture.stop` | Stop the active session |
| `capture.status` | Return the active (or most recent) session state, tracks, files, and time anchor |

## Start options

| Argument | Meaning |
| --- | --- |
| `types` | Required non-empty list: `video0`, `video1`, `audio`, `imu0`, `imu1`, `tof` |
| `segment_s` | Video segment length in seconds; `0` disables segmentation (default 60) |
| `duration_s` | Automatic stop time in seconds; `0` runs until stopped (default 0) |
| `imu_odr` | IMU output rate in Hz (default 120) |
| `audio_mode` | `mp4` embeds stereo audio in video files; `wav` writes a raw 4-channel file |
| `audio_mics` | Microphone indices to record, for example `[0, 1, 2]` |
| `audio_gain_db` | Recording gain in dB (default 0) |
| `enc` | Use the companion audio processor for a pure-audio session |
| `video` | `{w, h, fps, bitrate}` video configuration |
| `tof_hz` | ToF track rate in Hz (default 30) |
| `tof_arrays` | Stored planes: `depth`, `depth+amp`, or `all` |
| `auto_resume` | Continue after a thermal interruption as a new session; waits for capture to be allowed again for up to 600 s and continues at most 3 times |

`tof` and `video1` share a MIPI path and cannot be combined in one session.
Only one session can run at a time; another start returns HTTP 409. Track files
still being written use a `.part` suffix and are hidden from file listings
until finalized.

::: warning Thermal stops are protective
A session interrupted with `reason: "thermal"` was stopped because the device
reached its capture temperature limit. `auto_resume` waits for the thermal
policy to drop below level 3 (`no_capture`), for up to 600 s, and starts at
most 3 continuation sessions; do not disable thermal control or force a
restart while the device is hot. Repeated forced capture at high temperature can
overheat the fanless device. See
[Diagnostics](/guides/diagnostics#temperature-and-thermal-policy).
:::

## Lifecycle

A session moves through `starting`, `recording`, and then `closed` or
`interrupted`. Every transition emits `capture.state` with the same payload as
`capture.status`. `capture.start` returns immediately with `accepted: true`
and a session id:

```json
{"object":"regoggles.capture","method":"capture.start",
 "args":{"types":["video0","audio","imu0"],"duration_s":30}}
```

```json
{"result":{"accepted":true,"id":"20261127-101530",
 "dir":"/mnt/UDISK/recordings/20261127-101530","types":["video0","audio","imu0"]}}
```

## Errors

- `400 E_INVAL`: empty or unknown track list, invalid option, or incompatible
  audio options.
- `404 E_NOENT`: a requested camera or module is not present.
- `409 E_STATE`: another session is active, storage is below the capture
  reserve threshold reported by `files.storage`, or thermal policy blocks
  capture.
- `501 E_NOT_SUPPORTED`: the requested audio hardware capability is
  unavailable.

See [Capture](/start/capture-sessions),
[session.json](/reference/formats/session-json), and [Events](/api/events).
