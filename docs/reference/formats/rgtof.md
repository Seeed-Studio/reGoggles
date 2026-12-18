# .rgtof

An `.rgtof` file stores ToF frames after a 32-byte file header. All integers
are little-endian.

## Header

The header contains:

- magic `0x46544F52` (`ROTF`);
- format version and header length;
- width 54 and height 42;
- an array bitmask (`depth`, `amplitude`, `ambient`);
- nominal frame rate;
- the first timestamp.

Each frame has a 32-byte record header:

- magic `RGTF`;
- record length;
- sequence number;
- array bitmask;
- timestamp in ns from `CLOCK_MONOTONIC`, stamped in software after the V4L2 buffer is dequeued and copied;
- CRC-16 over the complete record, with the CRC field treated as zero.

The record payload contains each selected array as 4536 bytes. The default is
depth + amplitude; 30 fps is approximately 16 MB per minute. Orientation
follows `tof.flip.set`.

## Frame endpoint

While the ToF stream is active, `GET /v1/tof/frame.bin` returns the latest
frame:

| Offset | Content |
| --- | --- |
| 0 | `u32` magic `0x46544752` (`RGTF`) |
| 4 | `u16` version 1 |
| 6 | `u16` header length 32 |
| 8 | `u16` width 54 |
| 10 | `u16` height 42 |
| 12 | `u16` array bitmask: bit 0 depth, bit 1 amplitude, bit 2 ambient |
| 14 | `u16` flags |
| 16 | `u32` sequence |
| 20 | `u32` reserved |
| 24 | `u64` timestamp in ns, from `CLOCK_MONOTONIC` |
| 32 | Selected `u16[2268]` arrays in row-major order |

Timestamps in `.rgtof` records, `tof.samples` events, and the frame endpoint
come from `CLOCK_MONOTONIC`. They are taken in software by `tofd` after the
V4L2 buffer has been dequeued (DQBUF), copied, and queued back (QBUF), so they
mark when the frame was processed rather than the driver's capture time or
the sensor exposure time. Video, audio, and IMU tracks use `CLOCK_BOOTTIME`.
Both clocks start at boot and advance at the same rate while the system does
not suspend, so they line up only if the device has not suspended since boot
(or once the accumulated suspend offset has been compensated); they are
separate clock domains.

For depth values, bit 15 is a context flag, not part of the distance. Use
`value & 0x7FFF`; values below 30 mean no return. The module supplies raw
distance values; sensor calibration and post-processing are outside this
format.

The frame endpoint can be unpacked directly:

```python
import struct

HEADER = struct.Struct("<IHHHHHHIIQ")  # 32 bytes
depth = struct.unpack_from("<2268H", data, 32)
distance_mm = [value & 0x7FFF for value in depth]
```

Check the array bitmask in the header before reading optional amplitude or
ambient planes.

See [ToF](/guides/tof) and [ToF API](/api/objects/tof).
