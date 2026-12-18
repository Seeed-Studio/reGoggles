# session.json

Every capture session is a directory containing `session.json` plus the files
written by its tracks. The manifest records the session state, track
configuration, statistics, file list, and time anchor. The current schema is
version 3.

During an active session the manifest uses `starting` or `recording`. When the
session ends, it records `closed` or `interrupted`.

Minimal shape:

```json
{
  "schema": 3,
  "id": "20261127-101530",
  "dir": "/mnt/UDISK/recordings/20261127-101530",
  "state": "closed",
  "types": ["video0", "audio", "imu0"],
  "anchor": {"boottime_ns": 18122836653220, "epoch_ms": 1795765998169},
  "tracks": {},
  "files": []
}
```

## Fields

| Field | Meaning |
| --- | --- |
| `schema` | Manifest schema version (`3`) |
| `id` | Session identifier |
| `dir` | Session directory on the device |
| `state` | `starting`, `recording`, `closed`, or `interrupted` |
| `types` | Requested track names |
| `segment_s`, `duration_s` | Requested recording timing |
| `audio_mode`, `audio_enc`, `imu_odr` | Track settings, when applicable |
| `video` | Video mode, when a video track is present |
| `t_start_ms`, `t_end_ms`, `elapsed_s`, `boot_seq` | Session timing and boot identity |
| `anchor` | `boottime_ns` and `epoch_ms` used to map monotonic timestamps to wall time |
| `tracks` | Per-track status and output metadata |
| `files` | Data files belonging to the session (excluding the manifest) |
| `total_bytes` | Total size of listed data files |

Optional fields record automatic resumption (`auto_resume`, `resumed_from`,
`resumed_as`) and interruption details (`error`, `reason`).

## Anchor

Video, audio, and IMU tracks use `CLOCK_BOOTTIME`, which matches the anchor's
`boottime_ns` clock; convert a track timestamp with:

```text
wall_ms = anchor.epoch_ms + (ts_ns - anchor.boottime_ns) / 1_000_000
```

`.rgtof` records use `CLOCK_MONOTONIC`. Apply the same formula to a ToF
timestamp only if the device has not suspended since boot, or after adding the
accumulated suspend offset (`CLOCK_BOOTTIME - CLOCK_MONOTONIC`) to the
timestamp; no suspend during the session alone is not enough to guarantee
that the two clocks match.

The anchor stays valid across device restarts and time adjustments.

## Tracks

- **Video:** frame mode, audio codec, segment files, timing file, byte count,
  and thumbnail binding.
- **Audio:** mode (`mp4` or `wav`), channel/slot information, rate, timing
  file, and file metadata.
- **IMU:** `.rgimu` file, output rate, format, row count, block count, and byte
  count.
- **ToF:** `.rgtof` file, planes, frame rate, and recording statistics.

## Files

Each `files` item has a `name`, `size`, and `kind`; media entries can include
duration, thumbnail, and role fields. Files still being written end in `.part`
and are not listed until finalized.

See [Media formats](/reference/formats/media),
[.rgimu](/reference/formats/rgimu), [.rgtof](/reference/formats/rgtof), and
[Files](/guides/files-and-export).
