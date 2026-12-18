"""sys.stats publisher — periodic device stats as a synthetic WS event.

Temperature/memory/load/CPU% pushed on the /v1/events bridge every
period seconds (default 3, REGOGGLESD_STATS_PERIOD, 0 disables). Pulls
what already exists: sysd's sys.temp over ubus and /proc for the rest;
CPU% is the jiffies delta between ticks. The event rides the same
bridge as every bus event — clients subscribe with "sys.*" or "*".
"""
from __future__ import annotations

import os
import threading
import time
from typing import Optional


def _proc_stat_jiffies() -> Optional[tuple[int, int]]:
    """(total, idle) jiffies from /proc/stat, or None."""
    try:
        with open("/proc/stat") as f:
            parts = f.readline().split()[1:]
        vals = [int(v) for v in parts[:5]]
        return sum(vals), vals[3] + vals[4]
    except (OSError, ValueError, IndexError):
        return None


_MEM_KEYS = {"MemTotal": "mem_total_kb", "MemAvailable": "mem_available_kb",
             "SwapFree": "swap_free_kb"}


def _meminfo() -> dict:
    out = {}
    try:
        with open("/proc/meminfo") as f:
            for line in f:
                k, _, v = line.partition(":")
                if k in _MEM_KEYS:
                    out[_MEM_KEYS[k]] = int(v.strip().split()[0])
    except (OSError, ValueError, IndexError):
        pass
    return out


def _loadavg() -> list:
    try:
        with open("/proc/loadavg") as f:
            return [float(x) for x in f.read().split()[:3]]
    except (OSError, ValueError):
        return [0.0, 0.0, 0.0]


_last: dict = {}


def snapshot() -> dict:
    """The last sys.stats sample (cpu, load, memory, temperature) — the
    periodic half of the sys.stats method; empty before the first tick."""
    return dict(_last)


def start_stats_publisher(bridge, gateway, period_s: Optional[float] = None):
    """Launch the stats ticker (daemon thread); returns the thread."""
    if period_s is None:
        period_s = float(os.environ.get("REGOGGLESD_STATS_PERIOD", "3"))
    if period_s <= 0:
        return None

    def tick_loop():
        last = _proc_stat_jiffies()
        while True:
            time.sleep(period_s)
            now = _proc_stat_jiffies()
            cpu_pct = 0.0
            if now and last and now[0] > last[0]:
                d_total = now[0] - last[0]
                d_idle = now[1] - last[1]
                cpu_pct = round(100.0 * (d_total - d_idle) / d_total, 1)
            last = now

            payload = {"cpu_pct": cpu_pct, "load": _loadavg()}
            payload.update(_meminfo())
            try:
                temp = gateway.call("regoggles.system", "sys.temp", {})
                payload["cpu_temp_c"] = temp.get("cpu", 0)
            except Exception:
                pass   # sysd absent/restarting: stats still ship
            # publish_local fans out like any bus event (thread-safe)
            global _last
            _last = payload
            bridge.publish_local("sys.stats", payload)

    t = threading.Thread(target=tick_loop, daemon=True, name="sys-stats")
    t.start()
    return t
