# IMU

reGoggles exposes two IMUs: an on-board IMU (`imu0`) and an IMU on the external
camera module (`imu1`). Each IMU can be read on demand, streamed through
events, or recorded to a `.rgimu` file.

## Pipeline

<Diagram
  src="/diagrams/imu-pipeline.svg"
  alt="IMU pipeline diagram showing IMU 0 and IMU 1 feeding the lsm6dsv IIO driver and sensord, with read, live event, and .rgimu recording outputs"
  caption="Both IMUs share one driver path. Each can be read, streamed, or recorded, but not streamed and recorded at the same time."
/>

Each sample carries its own device timestamp on the same boot-time clock
(`CLOCK_BOOTTIME`) as video and audio. The camera frame-sync signal is exposed through DEN
and FSYNC; `sensor.sync.status` and `sensor.sync.config` report and change
those settings. On the current bench unit `imu1` falls back to polled reads
until its interrupt line is fixed.

## Read

`sensor.list` returns the available IMUs and their capabilities:

```json
{"object":"regoggles.sensor","method":"sensor.list","args":{}}
```

Use `sensor.imu.read` for a single sample. The response contains acceleration
in g, angular velocity in degrees per second, temperature when available, and
a device timestamp.

## Live

`sensor.live.start` moves an IMU's samples into the event stream. Samples
arrive in batched `imu.samples` events; subscribe with a WebSocket filter such
as `imu.samples`:

```json
{"object":"regoggles.sensor","method":"sensor.live.start","args":{"id":0,"odr":120}}
```

Use `sensor.live.stop` to release the IMU. On the same IMU, live streaming and
recording are mutually exclusive.

## Record

The usual way to record IMU data is through the `imu0` or `imu1` track of a
[capture session](/start/capture-sessions). The lower-level
`sensor.record.start` and `sensor.record.stop` methods write the same
`imu<N>.rgimu` track into an existing session directory.

`sensor.calib.status` and `sensor.calib.apply` manage calibration.
`sensor.sync.status` and `sensor.sync.config` expose camera-frame
synchronization settings.

Each `.rgimu` row carries its own timestamp. Samples may be dropped under
load, so use the timestamps in the file rather than assuming a fixed sample
period.

## Capture

Record both IMUs for 60 seconds:

```json
{"object":"regoggles.capture","method":"capture.start",
 "args":{"types":["imu0","imu1"],"imu_odr":120,"duration_s":60}}
```

The capture session shares its `CLOCK_BOOTTIME` clock with video and audio
(ToF records use `CLOCK_MONOTONIC`). The session manifest stores the
wall-clock anchor; individual samples keep their monotonic timestamps.

For details, see the [IMU API object](/api/objects/sensor),
[`.rgimu` format](/reference/formats/rgimu), and
[capture](/start/capture-sessions).
