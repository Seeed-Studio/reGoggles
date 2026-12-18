import binascii
import struct

import pytest

from regoggles_ros2 import session_formats as sf


def test_parse_video_timing_skips_comments_and_sorts():
    text = "# segment first last frames\n1 300 200 2\n0 100 50 3\nbad line\n"
    segs = sf.parse_video_timing(text)
    assert [(s.index, s.first_ts_ns, s.last_ts_ns, s.frames) for s in segs] == [
        (0, 100, 50, 3), (1, 300, 200, 2)]


def test_anchor_maps_boottime_to_epoch():
    anchor = {"boottime_ns": 602_798_107_324, "epoch_ms": 1_797_231_938_488}
    # 1 s after the anchor
    assert sf.anchor_epoch_ns(anchor, 603_798_107_324) == 1_797_231_939_488_000_000


def test_frame_ts_rebased_pts_uses_timing_first_frame():
    first = 603_487_450_000
    assert sf.frame_ts_ns(first, 0, 33_000_000) == first + 33_000_000


def test_frame_ts_absolute_pts_kept():
    first = 603_487_450_000
    # The docs promise boottime µs; that is then already absolute.
    assert sf.frame_ts_ns(first, first, first + 33_000_000) == first + 33_000_000


def _block(rows, seq=1, magic=0x52, ver=1, sid=3):
    body = b"".join(sf._ROW.pack(*row) for row in rows)
    head = struct.pack("<BBHIQH", magic, ver, sid, seq, rows[0][0], len(rows))
    crc = binascii.crc_hqx(head + body, 0xFFFF)
    return head + struct.pack("<H", crc) + body


def test_rgimu_reads_crc_checked_blocks_and_stops_at_corruption(tmp_path):
    path = tmp_path / "imu0.rgimu"
    good = _block([(1_000_000_000, 0, 0, 0, 0, 0, 16384, 5),
                   (1_008_333_333, 0, 0, 0, 0, -16384, 0, -5)], seq=1)
    bad = bytearray(_block([(2_000_000_000, 0, 0, 0, 0, 0, 0, 0)], seq=2))
    bad[-1] ^= 0xFF                      # corrupt the CRC
    path.write_bytes(good + bytes(bad))

    track = sf.RgimuTrack(str(path))
    assert len(track.samples) == 2
    assert track.bad_block == len(good)
    assert track.seq_ok
    assert track.shape == "imu0"
    assert track.duration_s() == pytest.approx(1 / 120.0)

    rows = list(sf.iter_imu(track.samples))
    ts, ax, ay, az, gx, gy, gz = rows[0]
    assert ts == 1_000_000_000
    assert ax == pytest.approx(0.0)
    assert az == pytest.approx(9.80665, rel=1e-6)
    assert gx == pytest.approx(0.0)
    assert rows[1][2] == pytest.approx(-9.80665, rel=1e-6)