# Capture

A capture session is one synchronized recording. Select any supported
combination of video, audio, IMU, and ToF tracks; the device starts them in a
fixed order, timestamps them on the session's monotonic clocks, and writes the
result to a single session directory.

## Tracks

| Track value | Source |
| --- | --- |
| `video0` | Built-in camera |
| `video1` | External camera module on expansion port 1 |
| `audio` | Microphone capture |
| `imu0` | On-board IMU |
| `imu1` | IMU associated with the external camera module |
| `tof` | ToF depth module on expansion port 2 |

Select the combination with `capture.start`. `tof` and `video1` share a MIPI
path and cannot be used in the same session. Only one capture session can run
at a time; another start returns `E_STATE` (HTTP 409).

## Lifecycle

A session moves through four states:

- `starting` — the device is assigning resources and starting tracks.
- `recording` — all requested tracks are running.
- `closed` — the session ended normally, either by `capture.stop` or by
  reaching `duration_s`.
- `interrupted` — a track disappeared or the device interrupted the session;
  the reason is reported in the session status.

Every transition emits `capture.state` with the same payload as
`capture.status`. `capture.stop` stops the active session. `capture.start`
can request automatic continuation after a thermal interruption with
`auto_resume`.

::: warning Do not force capture through a thermal stop
An `interrupted` session with `reason: "thermal"` was stopped by the device's
thermal policy to protect the hardware. `auto_resume` waits for the policy to
drop below level 3 (`no_capture`), for up to 600 s, and starts at most 3
continuation sessions. Do not disable the policy (`sys.thermal.set` with
`enabled: false`), raise its thresholds, or keep restarting capture after a
thermal stop — that can overheat the fanless device. See
[Diagnostics](/guides/diagnostics#temperature-and-thermal-policy)
and the [system API](/api/objects/system).
:::

<Diagram
  src="/diagrams/capture-lifecycle.svg"
  alt="Capture session lifecycle diagram showing starting, recording, closed, and interrupted states, the order in which tracks start, and restart recovery behavior"
  caption="A session moves from starting to recording, then to closed or interrupted. The gateway owns the state machine and emits a complete snapshot on each transition."
/>

## Files

Video, audio, and IMU tracks are timestamped on `CLOCK_BOOTTIME`; `.rgtof`
records use `CLOCK_MONOTONIC`, stamped in software after the buffer is
dequeued and copied. Both clocks start at boot and advance at the same rate
while the system does not suspend, so the track timestamps align directly only
if the device has not suspended since boot. Otherwise, add the suspend offset
accumulated up to that frame's sampling time to the ToF timestamp before
applying the session anchor. `session.json` stores the session metadata, track
statistics, file list, and a time anchor that maps device timestamps to
wall-clock time; see [session.json](/reference/formats/session-json) for the
conversion and offset details.

A session directory contains files from the selected tracks:

```text
session.json
cam0-*.mp4
cam0-*.jpg
cam0-*.timing
audio.wav
audio.timing
imu0.rgimu
tof.rgtof
```

The exact set depends on the selected tracks and audio mode. Files still being
written use a `.part` suffix and are hidden from file listings until they are
finalized.

<Diagram
  src="/diagrams/session-files.svg"
  alt="Capture session directory diagram showing which services write the manifest, video, audio, IMU, and ToF files, and how clients read or export them"
  caption="One session is one directory. Each native service writes its own output, and clients retrieve the files through the file API."
/>

## Usage

This request starts a 30-second capture with video, audio, and one IMU:

```bash
curl -s -X POST http://<device>/v1/call \
  -H 'Authorization: Bearer <token>' \
  -H 'Content-Type: application/json' \
  -d '{"object":"regoggles.capture","method":"capture.start","args":{"types":["video0","audio","imu0"],"duration_s":30}}'
```

The call returns `accepted: true` and a session ID. Follow `capture.state` on
`/v1/events` until the session reaches `closed`.

## Retrieve

Use `files.list` on `regoggles.files` to discover sessions and their files.
File bytes are served by the REST endpoints under `/v1/files/`, and complete
sessions can be exported as a package. See
[Files](/guides/files-and-export) and the
[capture API object](/api/objects/capture).

The file format is documented in
[session.json](/reference/formats/session-json) and
[Media formats](/reference/formats/media).
