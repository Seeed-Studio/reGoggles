# .rgimu

An `.rgimu` file stores IMU samples as a sequence of blocks. All integers are
little-endian. Each block is a 20-byte header followed by `rows × 22` bytes.

## Header

| Offset | Field | Type | Meaning |
| --- | --- | --- | --- |
| 0 | `magic` | u8 | `0x52` |
| 1 | `ver` | u8 | `1` |
| 2 | `stream_id` | u16 | `3` for IMU |
| 4 | `seq` | u32 | Block sequence number, starting at 1 |
| 8 | `ts` | u64 | Timestamp of the first row, in ns |
| 16 | `rows` | u16 | Number of rows in this block |
| 18 | `crc16` | u16 | CRC-16/CCITT-FALSE over header bytes 0–17 and all row bytes |

## Row

| Offset | Field | Type | Meaning |
| --- | --- | --- | --- |
| 0 | `ts` | u64 | Per-row timestamp, in ns |
| 8 | `gx, gy, gz, ax, ay, az, temp` | s16 × 7 | Raw sensor counts |

For the documented ±2 g and ±250 dps range (`8.75 mdps/LSB` for the gyroscope),
the reference conversion is:

```text
acceleration_g = ax / 16384
angular_rate_dps = gx * 0.00875
temperature_c = temp_count + 25
```

This is the same conversion used by `tools/rgimu.py` and the ROS 2 bridge.

## Rules

- Every row has its own timestamp. Do not infer a fixed interval from the
  sample index; load can cause dropped samples.
- Number of rows may be smaller in the final block.
- A truncated final block fails CRC; keep the last valid block and stop.
- At 120 Hz, one IMU uses about 2.6 KB/s.

## Reader example

```python
import struct

HEADER = struct.Struct("<BBHIQHH")  # 20 bytes
ROW = struct.Struct("<Q7h")         # 22 bytes
```

Read one header, unpack `rows` entries with `ROW`, and validate the CRC over
header bytes `0..17` plus the row bytes before using the block.

The repository includes `tools/rgimu.py` for validating blocks and exporting
counter values as CSV.

See [IMU](/guides/imu) and
[session.json](/reference/formats/session-json).
