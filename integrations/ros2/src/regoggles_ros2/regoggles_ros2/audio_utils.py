"""WAV and ``audio.timing`` helpers for the record-then-publish audio path."""
from __future__ import annotations

import wave
from dataclasses import dataclass
from typing import Iterator, Optional


@dataclass
class WavInfo:
    rate: int
    channels: int
    sampwidth: int
    frames: int
    data: bytes

    @property
    def bytes_per_frame(self) -> int:
        return self.channels * self.sampwidth

    @property
    def duration_s(self) -> float:
        return self.frames / float(self.rate) if self.rate else 0.0


def read_wav(path: str) -> WavInfo:
    with wave.open(path, "rb") as wf:
        rate = wf.getframerate()
        channels = wf.getnchannels()
        sampwidth = wf.getsampwidth()
        frames = wf.getnframes()
        data = wf.readframes(frames)
    return WavInfo(rate=rate, channels=channels, sampwidth=sampwidth,
                   frames=frames, data=data)


def parse_timing(path: str) -> list[tuple[int, int]]:
    """Read ``audio.timing``: one ``cumulative_frames ts_ns`` pair per line."""
    points: list[tuple[int, int]] = []
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as fh:
            for line in fh:
                line = line.strip()
                if not line or line.startswith("#"):
                    continue
                parts = line.split()
                if len(parts) < 2:
                    continue
                try:
                    points.append((int(parts[0]), int(parts[1])))
                except ValueError:
                    continue
    except FileNotFoundError:
        return []
    points.sort(key=lambda p: p[0])
    return points


def ts_for_frame(points: list[tuple[int, int]], frame: int,
                 rate: Optional[int] = None) -> Optional[int]:
    """Linear interpolation/extrapolation of frame index -> ts_ns.

    ``audio.timing`` writes one point every 10 s and at discontinuities, so a
    session shorter than 10 s has only the first point.  With ``rate`` the
    timestamp then advances by sample count instead of staying constant.
    """
    if not points:
        return None
    if len(points) == 1:
        if rate:
            return points[0][1] + int(frame * 1e9 / rate)
        return points[0][1]
    frame = int(frame)
    if frame <= points[0][0]:
        (f0, t0), (f1, t1) = points[0], points[1]
    elif frame >= points[-1][0]:
        (f0, t0), (f1, t1) = points[-2], points[-1]
    else:
        lo = 0
        hi = len(points) - 1
        while hi - lo > 1:
            mid = (lo + hi) // 2
            if points[mid][0] <= frame:
                lo = mid
            else:
                hi = mid
        (f0, t0), (f1, t1) = points[lo], points[hi]
    if f1 == f0:
        return t0
    return int(t0 + (t1 - t0) * (frame - f0) / (f1 - f0))


def iter_chunks(info: WavInfo, chunk_ms: int) -> Iterator[tuple[int, int, bytes]]:
    """Yield ``(start_frame, start_ts_ns_or_-1, bytes)`` for each PCM chunk."""
    if chunk_ms <= 0:
        chunk_ms = 100
    chunk_frames = max(1, int(info.rate * chunk_ms / 1000.0))
    chunk_bytes = chunk_frames * info.bytes_per_frame
    total = len(info.data)
    start = 0
    frame = 0
    while start < total:
        end = min(start + chunk_bytes, total)
        yield frame, -1, info.data[start:end]
        start = end
        frame += chunk_frames