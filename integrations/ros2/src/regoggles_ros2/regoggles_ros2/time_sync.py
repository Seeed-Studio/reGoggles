"""Time base helpers for the reGoggles ROS2 bridge.

The device stamps every sample with CLOCK_BOOTTIME. ``sys.info`` returns an
anchor pair (``boottime_ns``, ``epoch_ms``) sampled at the same instant, so a
device timestamp converts to an epoch timestamp with one affine map. The map is
kept in :class:`AnchorStore` and replaced atomically whenever the device
refreshes its anchor.

RTSP frames arrive with a stream-relative PTS, not the device boottime. The
first frame is used to estimate an offset; subsequent frames are mapped with
that offset. This is a best-effort live mapping (arrival latency included);
the exact path is the recorded session.
"""
from __future__ import annotations

import threading
import time
from dataclasses import dataclass
from typing import Optional


@dataclass(frozen=True)
class Anchor:
    boottime_ns: int
    epoch_ms: int

    def to_epoch_ns(self, boottime_ns: int) -> int:
        return self.epoch_ms * 1_000_000 + (int(boottime_ns) - self.boottime_ns)

    def boottime_now(self, host_epoch_ns: Optional[int] = None) -> int:
        """Estimate the device boottime now from the host clock.

        This assumes the host and device wall clocks are aligned (the bridge
        calls ``sys.time.set`` at start). It is only used to seed the RTSP
        offset and for health checks, never for per-sample stamps.
        """
        if host_epoch_ns is None:
            host_epoch_ns = time.time_ns()
        return self.boottime_ns + (host_epoch_ns - self.epoch_ms * 1_000_000)


class AnchorStore:
    """Thread-safe current device anchor."""

    def __init__(self) -> None:
        self._anchor: Optional[Anchor] = None
        self._lock = threading.Lock()

    def update(self, anchor: Anchor) -> None:
        with self._lock:
            self._anchor = anchor

    def update_from_info(self, info: dict) -> Anchor:
        raw = info.get("anchor") or {}
        boot = int(raw.get("boottime_ns", 0))
        epoch_ms = int(raw.get("epoch_ms", 0))
        if boot <= 0 or epoch_ms <= 0:
            raise ValueError("sys.info has no usable anchor")
        anchor = Anchor(boottime_ns=boot, epoch_ms=epoch_ms)
        self.update(anchor)
        return anchor

    def get(self) -> Optional[Anchor]:
        with self._lock:
            return self._anchor

    def require(self) -> Anchor:
        anchor = self.get()
        if anchor is None:
            raise RuntimeError("device time anchor is not available yet")
        return anchor

    def to_epoch_ns(self, boottime_ns: int) -> int:
        return self.require().to_epoch_ns(boottime_ns)


class OffsetTimeMapper:
    """Map a stream-relative timestamp to the device boottime axis.

    ``add_pair(stream_ns, boottime_ns)`` seeds/refreshes the offset. We use a
    simple offset (not a slope) because the RTSP clock and the device clock
    run at the same rate; a long soak test can replace this with a linear fit
    if drift is measurable.
    """

    def __init__(self, max_pairs: int = 64) -> None:
        self._pairs: list[tuple[int, int]] = []
        self._max_pairs = max_pairs
        self._lock = threading.Lock()

    def add_pair(self, stream_ns: int, boottime_ns: int) -> None:
        with self._lock:
            self._pairs.append((int(stream_ns), int(boottime_ns)))
            if len(self._pairs) > self._max_pairs:
                del self._pairs[: len(self._pairs) - self._max_pairs]

    def reset(self) -> None:
        """Drop the offset estimate; call when a stream restarts.

        A restarted RTSP pipeline numbers its PTS from zero again; keeping
        the old pairs would make the least-squares map mix two epochs and
        emit timestamps tens of seconds off (seen after photo pause/resume).
        """
        with self._lock:
            self._pairs.clear()

    def last_stream_ns(self) -> Optional[int]:
        with self._lock:
            return self._pairs[-1][0] if self._pairs else None

    def ready(self) -> bool:
        with self._lock:
            return bool(self._pairs)

    def map(self, stream_ns: int) -> Optional[int]:
        with self._lock:
            if not self._pairs:
                return None
            if len(self._pairs) == 1:
                s, b = self._pairs[0]
                return b + (int(stream_ns) - s)
            # Least-squares slope/intercept over recent pairs.
            n = len(self._pairs)
            sx = sum(p[0] for p in self._pairs)
            sy = sum(p[1] for p in self._pairs)
            sxx = sum(p[0] * p[0] for p in self._pairs)
            sxy = sum(p[0] * p[1] for p in self._pairs)
            denom = n * sxx - sx * sx
            if denom == 0:
                s, b = self._pairs[-1]
                return b + (int(stream_ns) - s)
            slope = (n * sxy - sx * sy) / denom
            intercept = (sy - slope * sx) / n
            return int(slope * int(stream_ns) + intercept)

    def offset_ns(self) -> Optional[int]:
        with self._lock:
            if not self._pairs:
                return None
            s, b = self._pairs[-1]
            return b - s