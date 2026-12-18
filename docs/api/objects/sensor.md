# regoggles.sensor

IMU sampling, live event streams, recording, calibration, and camera-frame
synchronization.

## Methods

| Method | Purpose |
| --- | --- |
| `sensor.list` | List IMUs, capabilities, and calibration availability |
| `sensor.imu.read` | Read one sample from an IMU |
| `sensor.live.start` | Start `imu.samples` events for an IMU |
| `sensor.live.stop` | Stop live IMU events |
| `sensor.record.start` | Low-level `.rgimu` recording into a session directory |
| `sensor.record.stop` | Stop the low-level IMU recording |
| `sensor.record.status` | Report active IMU recordings |
| `sensor.calib.status` | Report calibration state |
| `sensor.calib.apply` | Apply calibration data |
| `sensor.sync.status` | Report camera-frame sync state |
| `sensor.sync.config` | Configure camera-frame sync settings |
| `sensor.stream.start` | Start a high-speed on-device IMU stream |
| `sensor.stream.stop` | Stop the high-speed on-device stream |

## Leases and data

Each IMU has one exclusive lease. Live streaming and recording cannot use the
same IMU at the same time. A capture session releases the live view before it
claims the recording lease, and a lease is released when its consumer
disappears.

`sensor.imu.read` returns acceleration in g, angular velocity in degrees per
second, temperature when available, and a device timestamp. Live samples are
batched into `imu.samples` events with rows in the form
`[ts_ns, ax, ay, az, gx, gy, gz]`.

`sensor.record.start` writes a `.rgimu` file into an existing session
directory. The normal path is the `imu0` or `imu1` track of a capture session,
which uses the same recording primitive. Every row carries its own timestamp;
samples can be missing under load.

## Sync and calibration

`sensor.calib.status` and `sensor.calib.apply` inspect and apply calibration
data. `sensor.sync.status` and `sensor.sync.config` expose camera-frame
synchronization settings. The selected IMU can be calibrated and synchronized
independently of the other IMU.

## Errors

- `400 E_INVAL`: invalid IMU id, rate, or argument type.
- `404 E_NOENT`: IMU not present.
- `409 E_STATE`: IMU already owned by a live stream, recording, or capture.

See [IMU](/guides/imu) and [.rgimu](/reference/formats/rgimu).
