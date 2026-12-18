import os
import tempfile
import wave

from regoggles_ros2.audio_utils import (
    iter_chunks,
    parse_timing,
    read_wav,
    ts_for_frame,
)


def _write_wav(path, rate=16000, channels=4, frames=1600, sampwidth=2):
    data = b"\x01\x00" * channels * frames
    with wave.open(path, "wb") as wf:
        wf.setnchannels(channels)
        wf.setsampwidth(sampwidth)
        wf.setframerate(rate)
        wf.writeframes(data)
    return data


def test_read_wav_and_chunks():
    with tempfile.TemporaryDirectory() as tmp:
        path = os.path.join(tmp, "audio.wav")
        data = _write_wav(path, frames=3200)
        info = read_wav(path)
        assert info.rate == 16000
        assert info.channels == 4
        assert info.sampwidth == 2
        assert info.frames == 3200
        assert info.data == data
        assert info.bytes_per_frame == 8
        chunks = list(iter_chunks(info, chunk_ms=100))  # 1600 frames per chunk
        assert len(chunks) == 2
        assert chunks[0][0] == 0
        assert chunks[1][0] == 1600
        assert sum(len(c[2]) for c in chunks) == len(data)


def test_parse_timing_and_interpolation():
    with tempfile.TemporaryDirectory() as tmp:
        path = os.path.join(tmp, "audio.timing")
        with open(path, "w", encoding="utf-8") as fh:
            fh.write("0 1000000\n160000 16000000\n")
        points = parse_timing(path)
        assert points == [(0, 1_000_000), (160_000, 16_000_000)]
        assert ts_for_frame(points, 0) == 1_000_000
        assert ts_for_frame(points, 80_000) == 8_500_000
        # Extrapolation before the first point and after the last.
        assert ts_for_frame(points, -160_000) == -14_000_000
        assert ts_for_frame(points, 320_000) == 31_000_000


def test_single_timing_point_advances_with_sample_rate():
    # audio.timing has one point for sessions shorter than 10 s.
    points = [(0, 5_000_000_000)]
    assert ts_for_frame(points, 0, 16000) == 5_000_000_000
    assert ts_for_frame(points, 16000, 16000) == 6_000_000_000
    assert ts_for_frame(points, 8000, 16000) == 5_500_000_000
    # Without a rate the old constant-stamp behaviour is kept.
    assert ts_for_frame(points, 8000) == 5_000_000_000


def test_parse_timing_missing_file():
    assert parse_timing("/nonexistent/audio.timing") == []
    assert ts_for_frame([], 10) is None