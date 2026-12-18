#!/usr/bin/env python3
"""rgimu.py — reader for .rgimu v1 files (IMU tracks of a capture session).

Format (docs/reference/formats/rgimu.md), little-endian throughout:

    block = header 20 B + rows × 22 B
    header: magic u8 0x52 | ver u8 1 | stream_id u16 (3 = IMU) | seq u32
            | ts u64 (boottime ns of the first row) | rows u16
            | crc16 u16 (CRC-16/CCITT-FALSE over header[0:18] + rows)
    row:    ts u64 boottime ns | gx,gy,gz,ax,ay,az,temp s16 (raw counts)

Every row carries its own timestamp: the driver samples through one
interrupt per data-ready and drops samples when that interrupt is late,
so rows are NOT evenly spaced under load. A truncated
or corrupt block ends the readable part; everything before it is good.

Usage (host side, stdlib only):
    rgimu.py check <session dir | imuN.rgimu>...   validate, gaps, rate
    rgimu.py csv  <imuN.rgimu>                     rows as CSV (raw and scaled)
"""
import binascii
import glob
import os
import statistics
import struct
import sys

BLOCK = struct.Struct("<BBHIQHH")
ROW = struct.Struct("<Q7h")
assert BLOCK.size == 20 and ROW.size == 22

G_PER_LSB = 1.0 / 16384.0          # ±2 g (CTRL8)
DPS_PER_LSB = 8.75 / 1000.0        # ±250 dps (CTRL6)
TEMP_ZERO_C = 25.0                 # datasheet: 0 LSB = 25 °C, 1 LSB/°C


class Track:
    """Rows of one .rgimu file as parallel lists; `bad_block` is the byte
    offset where reading stopped (None when the whole file is sound)."""

    def __init__(self, path):
        self.path = path
        self.ts, self.gyro, self.accel, self.temp, self.blocks = [], [], [], [], []
        self.bad_block = None
        self.seq_ok = True
        data = open(path, "rb").read()
        off, seqs = 0, []
        while off < len(data):
            if off + BLOCK.size > len(data):
                self.bad_block = off
                break
            magic, ver, sid, seq, _ts, n, crc = BLOCK.unpack_from(data, off)
            end = off + BLOCK.size + n * ROW.size
            if end > len(data) or magic != 0x52 or ver != 1 or sid != 3 \
                    or binascii.crc_hqx(data[off:off + 18] + data[off + BLOCK.size:end],
                                        0xFFFF) != crc:
                self.bad_block = off
                break
            for i in range(n):
                t, gx, gy, gz, ax, ay, az, tmp = ROW.unpack_from(
                    data, off + BLOCK.size + i * ROW.size)
                self.ts.append(t)
                self.gyro.append((gx, gy, gz))
                self.accel.append((ax, ay, az))
                self.temp.append(tmp)
            seqs.append(seq)
            self.blocks.append(n)
            off = end
        self.seq_ok = seqs == list(range(1, len(seqs) + 1))

    @property
    def seconds(self):
        return (self.ts[-1] - self.ts[0]) / 1e9 if len(self.ts) > 1 else 0.0

    def rate_hz(self):
        return (len(self.ts) - 1) / self.seconds if self.seconds > 0 else 0.0

    def gaps(self):
        """(row index, missing rows) where the spacing exceeds 1.6× the
        median; a solver sees the same information in the timestamps."""
        dts = [b - a for a, b in zip(self.ts, self.ts[1:])]
        if not dts:
            return []
        med = statistics.median(dts)
        return [(i + 1, round((dt - med) / med)) for i, dt in enumerate(dts)
                if dt > 1.6 * med]


def _files(args):
    out = []
    for a in args:
        out += sorted(glob.glob(os.path.join(a.rstrip("/"), "imu*.rgimu"))) \
            if os.path.isdir(a) else [a]
    return out


def cmd_check(args):
    ok = True
    for path in _files(args):
        t = Track(path)
        dts = [(b - a) / 1e6 for a, b in zip(t.ts, t.ts[1:])]
        gaps = t.gaps()
        print("%s: %d blocks, %d rows, %.2f s, %.1f Hz" % (
            os.path.basename(path), len(t.blocks), len(t.ts), t.seconds, t.rate_hz()))
        print("   crc/seq %s%s | row dt ms median %.3f max %.2f | gaps %d (≈ %d rows missing)"
              % ("ok" if t.bad_block is None else "BAD at byte %d" % t.bad_block,
                 "" if t.seq_ok else ", seq NOT contiguous",
                 statistics.median(dts) if dts else 0, max(dts) if dts else 0,
                 len(gaps), sum(g[1] for g in gaps)))
        if t.ts:
            a = [statistics.mean(x[i] for x in t.accel) * G_PER_LSB for i in range(3)]
            g = [statistics.mean(x[i] for x in t.gyro) * DPS_PER_LSB for i in range(3)]
            print("   mean accel g (%.3f, %.3f, %.3f) | mean gyro dps (%.2f, %.2f, %.2f)"
                  % (a[0], a[1], a[2], g[0], g[1], g[2]))
        ok = ok and t.bad_block is None and t.seq_ok
    return 0 if ok else 1


def cmd_csv(args):
    t = Track(args[0])
    print("ts_ns,gx,gy,gz,ax,ay,az,temp_c,gyro_dps_x,gyro_dps_y,gyro_dps_z,"
          "accel_g_x,accel_g_y,accel_g_z")
    for i, ts in enumerate(t.ts):
        gx, gy, gz = t.gyro[i]
        ax, ay, az = t.accel[i]
        print("%d,%d,%d,%d,%d,%d,%d,%.2f,%.3f,%.3f,%.3f,%.5f,%.5f,%.5f" % (
            ts, gx, gy, gz, ax, ay, az, TEMP_ZERO_C + t.temp[i],
            gx * DPS_PER_LSB, gy * DPS_PER_LSB, gz * DPS_PER_LSB,
            ax * G_PER_LSB, ay * G_PER_LSB, az * G_PER_LSB))
    return 0


def main(argv):
    if len(argv) >= 3 and argv[1] == "check":
        return cmd_check(argv[2:])
    if len(argv) == 3 and argv[1] == "csv":
        return cmd_csv(argv[2:])
    print(__doc__.strip())
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
