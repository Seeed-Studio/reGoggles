"""OS-level stats for the console (the sys.stats method).

Kernel/host facts (memory, load, storage, uptime) are read here rather than
added to sysd: they are daemon-level observations of the OS, not subsystem
facts an IDL service owns — and this keeps the C services untouched while
the console evolves. Everything degrades to absence, never 5xx.
"""
from __future__ import annotations

import os

_KB = 1024


def sysstat() -> dict:
    return {
        "mem_kb": _meminfo(),
        "load": _loadavg(),
        "storage": _storage(),
        "net": _net(),
        "uptime_s": _uptime(),
    }


_MEM_FIELDS = ("MemTotal", "MemFree", "MemAvailable", "Buffers", "Cached",
               "Shmem", "SwapTotal", "SwapFree")


def _meminfo() -> dict:
    try:
        out: dict[str, int] = {}
        with open("/proc/meminfo") as f:
            for line in f:
                key, _, rest = line.partition(":")
                key = key.strip()
                if key in _MEM_FIELDS:
                    out[key] = int(rest.split()[0])  # kB
        return out
    except (OSError, ValueError, IndexError):
        return {}


def _loadavg() -> list[float]:
    try:
        with open("/proc/loadavg") as f:
            return [float(v) for v in f.read().split()[:3]]
    except (OSError, ValueError):
        return []


_MOUNTS = ("/", "/data", "/mnt/UDISK", "/tmp")


def _storage() -> list[dict]:
    out = []
    for mount in _MOUNTS:
        try:
            st = os.statvfs(mount)
        except OSError:
            continue  # not mounted on this device — absent, not an error
        out.append({
            "mount": mount,
            "total": st.f_frsize * st.f_blocks,
            "free": st.f_frsize * st.f_bavail,
        })
    return out


def _uptime() -> float:
    try:
        with open("/proc/uptime") as f:
            return float(f.read().split()[0])
    except (OSError, ValueError):
        return 0.0


# SIOCGIFADDR for the interface IP; MAC straight from sysfs
_SIOCGIFADDR = 0x8915


def _net() -> list[dict]:
    import fcntl
    import socket
    import struct as _struct

    out = []
    try:
        names = sorted(os.listdir("/sys/class/net"))
    except OSError:
        return out
    for name in names:
        # virtual pseudo-interfaces (lo, sit0, …) have no backing device
        if not os.path.exists(f"/sys/class/net/{name}/device"):
            continue
        entry: dict = {"name": name, "ip": "", "mac": ""}
        try:
            with open(f"/sys/class/net/{name}/address") as f:
                entry["mac"] = f.read().strip()
        except OSError:
            pass
        try:
            sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            try:
                packed = _struct.pack("256s", name.encode()[:255])
                info = fcntl.ioctl(sock, _SIOCGIFADDR, packed)
                entry["ip"] = socket.inet_ntoa(info[20:24])
            finally:
                sock.close()
        except OSError:
            pass  # no address assigned
        out.append(entry)
    return out
