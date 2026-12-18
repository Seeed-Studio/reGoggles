"""regoggles.thermal — the thermal policy's level as this process sees it.

sysd owns the policy (thermal.c): it decides the level and broadcasts
`sys.thermal`. The gateway keeps the latest level and limits, so that a
call the policy refuses answers 409 at once, a running capture knows when
the policy ended it, and a download knows the pace asked of it.

Unknown is level 0: a policy that cannot be asked (sysd not up, bus error)
never blocks a call. A value older than STALE_S is asked for again — an
event does not survive a bus reconnect.
"""
from __future__ import annotations

import threading
import time

STALE_S = 60.0
NAMES = ("ok", "limited", "no_stream", "no_capture", "shutdown")
THERMAL = "thermal"

# What the policy refuses, and from which level on. The C daemons answer a
# bare 409 over ubus: the reason and the words are added at the edge, the
# same ones on HTTP and on the Bluetooth pipe.
REFUSES = {
    ("regoggles.camera", "camera.stream.start"): (2, "starting a stream"),
    ("regoggles.camera", "camera.record.start"): (3, "starting a recording"),
    ("regoggles.capture", "capture.start"): (3, "starting a capture"),
}


def refusal(obj, method, http: int, thermal) -> tuple[str, dict]:
    """(message, {reason}) when the policy is what refused a 409; ("", {})
    for any other 409 (the caller's own message stands)."""
    need = REFUSES.get((obj, method))
    if http != 409 or need is None or thermal.level() < need[0]:
        return "", {}
    return ("the device is too hot (%s): %s is refused until it cools down"
            % (thermal.describe(), need[1]), {"reason": THERMAL})


class Thermal:
    def __init__(self, gateway) -> None:
        self._gw = gateway
        self._lock = threading.Lock()
        self._level = 0
        self._limits: dict = {}
        self._at = 0.0                 # monotonic time of the last answer

    def _store(self, st: dict) -> int:
        try:
            level = int(st.get("level", 0))
        except (TypeError, ValueError):
            level = 0
        if not 0 <= level < len(NAMES):
            level = 0
        limits = st.get("limits")
        with self._lock:
            self._level = level
            self._limits = dict(limits) if isinstance(limits, dict) else {}
            self._at = time.monotonic()
        return level

    def refresh(self) -> int:
        """Ask sysd now; an unreachable policy is level 0."""
        try:
            st = self._gw.call("regoggles.system", "sys.thermal", {})
        except Exception:
            st = {}
        return self._store(st if isinstance(st, dict) else {})

    def level(self) -> int:
        with self._lock:
            level, age = self._level, time.monotonic() - self._at
        return self.refresh() if age >= STALE_S else level

    def describe(self) -> str:
        """"level 2, no_stream" for the messages."""
        with self._lock:
            return f"level {self._level}, {NAMES[self._level]}"

    def down_limit(self) -> int:
        """Download pace the policy asks for, bytes/s; 0 = none."""
        with self._lock:
            raw = self._limits.get("down_bytes_per_s", 0) if self._level >= 1 else 0
        try:
            return max(0, int(raw))
        except (TypeError, ValueError):
            return 0

    def on_event(self, name, data=None) -> None:
        if name == "sys.thermal" and isinstance(data, dict):
            self._store(data)
