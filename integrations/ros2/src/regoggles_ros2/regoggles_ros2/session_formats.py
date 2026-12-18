"""Parsers for the on-device capture session formats.

Pure stdlib, no rclpy: the offline exporter (``tools/session_to_bag.py``)
and its unit tests both import this module.  Formats are documented in
``docs/reference/formats/session-json.md``:

* ``session.json`` — schema 3 manifest; ``anchor`` maps CLOCK_BOOTTIME ns
  to epoch ms: ``epoch_ms = anchor.epoch_ms + (ts - anchor.boottime_ns)/1e6``.
* ``cam<N>-<epoch>.timing`` — one line per muxed segment:
  ``segment first_frame_ts_ns last_frame_ts_ns frame_count``.
* ``audio.timing`` — ``cumulative_frames ts_ns`` points (handled by
  :mod:`regoggles_ros2.audio_utils`).
* ``imu<N>.rgimu`` — 20 B block header + rows of 22 B, CRC-16/CCITT-FALSE.
"""
from __future__ import annotations

import binascii
import struct
from dataclasses import dataclass
from typing import Iterable, Optional

G_PER_LSB = 1.0 / 16384.0          # ±2 g full scale
DPS_PER_LSB = 8.75 / 1000.0        # ±250 dps full scale
TEMP_ZERO_C = 25.0                 # 0 LSB = 25 °C, 1 LSB/°C

_BLOCK = struct.Struct("<BBHIQHH")
_ROW = struct.Struct("<Q7h")
assert _BLOCK.size == 20 and _ROW.size == 22


@dataclass(frozen=True)
class VideoSegment:
    index: int
    first_ts_ns: int
    last_ts_ns: int
    frames: int


def parse_video_timing(text: str) -> list[VideoSegment]:
    """Parse one ``camN-<epoch>.timing`` file (comments/blank lines allowed)."""
    segments: list[VideoSegment] = []
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split()
        if len(parts) < 4:
            continue
        try:
            segments.append(VideoSegment(int(parts[0]), int(parts[1]),
                                         int(parts[2]), int(parts[3])))
        except ValueError:
            continue
    segments.sort(key=lambda s: s.index)
    return segments


def read_video_timing(path: str) -> list[VideoSegment]:
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as fh:
            return parse_video_timing(fh.read())
    except OSError:
        return []


def anchor_epoch_ns(anchor: dict, ts_ns: int) -> int:
    """Map a device CLOCK_BOOTTIME timestamp to Unix epoch nanoseconds."""
    return int(anchor["epoch_ms"]) * 1_000_000 + (int(ts_ns) - int(anchor["boottime_ns"]))


def frame_ts_ns(first_ts_ns: int, base_pts_ns: int, pts_ns: int) -> int:
    """Timestamp of one decoded frame.

    The device documents MP4 PTS as CLOCK_BOOTTIME µs, but the Allwinner
    muxer on 0.0.6 rebases each segment to 0.  Detect which convention a
    file uses from its first packet and use the ``.timing`` first frame
    as the absolute anchor either way.
    """
    if base_pts_ns and abs(base_pts_ns - first_ts_ns) <= 5_000_000_000:
        return int(pts_ns)
    return int(first_ts_ns + (pts_ns - base_pts_ns))


@dataclass
class ImuSample:
    ts_ns: int
    gx: int
    gy: int
    gz: int
    ax: int
    ay: int
    az: int
    temp: int


class RgimuTrack:
    """Rows of one ``imuN.rgimu`` file, in file order.

    ``bad_block`` is the byte offset where reading stopped (None if the
    whole file is sound); a truncated/corrupt block ends the readable
    part, and everything before it is kept.  Every row carries its own
    timestamp, so gaps are visible in ``samples``.
    """

    def __init__(self, path: str) -> None:
        self.path = path
        self.samples: list[ImuSample] = []
        self.blocks: list[int] = []
        self.bad_block: Optional[int] = None
        self.seq_ok = True
        self._read()

    def _read(self) -> None:
        with open(self.path, "rb") as fh:
            data = fh.read()
        off = 0
        seqs: list[int] = []
        while off < len(data):
            if off + _BLOCK.size > len(data):
                self.bad_block = off
                break
            magic, ver, sid, seq, _ts, rows, crc = _BLOCK.unpack_from(data, off)
            end = off + _BLOCK.size + rows * _ROW.size
            body = data[off + _BLOCK.size:end]
            if (end > len(data) or magic != 0x52 or ver != 1 or sid != 3
                    or binascii.crc_hqx(data[off:off + 18] + body, 0xFFFF) != crc):
                self.bad_block = off
                break
            for i in range(rows):
                t, gx, gy, gz, ax, ay, az, temp = _ROW.unpack_from(
                    data, off + _BLOCK.size + i * _ROW.size)
                self.samples.append(ImuSample(t, gx, gy, gz, ax, ay, az, temp))
            seqs.append(seq)
            self.blocks.append(rows)
            off = end
        self.seq_ok = seqs == list(range(1, len(seqs) + 1))

    @property
    def shape(self) -> str:
        """``imu0`` / ``imu1`` from the filename (used for the topic/frame)."""
        name = self.path.rsplit("/", 1)[-1]
        return name.split(".", 1)[0]

    def duration_s(self) -> float:
        if len(self.samples) < 2:
            return 0.0
        return (self.samples[-1].ts_ns - self.samples[0].ts_ns) / 1e9

    def rates(self) -> tuple[float, float]:
        """(accel m/s², gyro rad/s) scale factors applied per sample."""
        return G_PER_LSB * 9.80665, DPS_PER_LSB * 3.141592653589793 / 180.0


def iter_imu(samples: Iterable[ImuSample]):
    """Yield ``(ts_ns, ax, ay, az, gx, gy, gz)`` in SI units."""
    for s in samples:
        yield (s.ts_ns, s.ax * G_PER_LSB * 9.80665, s.ay * G_PER_LSB * 9.80665,
               s.az * G_PER_LSB * 9.80665, s.gx * DPS_PER_LSB * 0.017453292519943295,
               s.gy * DPS_PER_LSB * 0.017453292519943295,
               s.gz * DPS_PER_LSB * 0.017453292519943295)