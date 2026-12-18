"""regoggles.streamcap — the stream height cap for clients not on the USB cable.

sysd owns the values (streamcap.c: `sys.stream` -> dual_max_h and
single_max_h, 0 = no cap; defaults 720 and 0). camerad applies them —
`camera.stream.start` takes both and caps each camera to the one in
force (both cameras streaming, or one). Only this process knows which
link a caller arrived on: the USB host holds the address sys.usb.mode
calls host_ip; a hotspot or router client, and the Bluetooth pipe, get
the values put into camera.stream.start unless the caller named them.

Unknown is no cap: a policy that cannot be asked never blocks a start.
"""
from __future__ import annotations

import threading
import time

STALE_S = 60.0
TARGET = ("regoggles.camera", "camera.stream.start")


class StreamCap:
    def __init__(self, gateway) -> None:
        self._gw = gateway
        self._lock = threading.Lock()
        self._dual = 0
        self._single = 0
        self._host_ip = ""
        self._at = 0.0                 # monotonic time of the last answer

    def refresh(self) -> bool:
        """Ask sysd now. False when it did not answer: the last answer stays
        and the cache stays stale, so the next start asks again instead of
        running a minute on a guess."""
        try:
            st = self._gw.call("regoggles.system", "sys.stream", {})
            usb = self._gw.call("regoggles.system", "sys.usb.mode", {})
        except Exception:
            return False
        if not isinstance(st, dict) or not isinstance(usb, dict):
            return False
        try:
            dual = max(0, int(st.get("dual_max_h", 0)))
            single = max(0, int(st.get("single_max_h", 0)))
        except (TypeError, ValueError, AttributeError):
            return False
        with self._lock:
            self._dual, self._single = dual, single
            self._host_ip = str(usb.get("host_ip") or "")
            self._at = time.monotonic()
        return True

    def _current(self) -> tuple[int, int, str]:
        with self._lock:
            dual, single, host = self._dual, self._single, self._host_ip
            age = time.monotonic() - self._at
        if age >= STALE_S:
            self.refresh()
            with self._lock:
                dual, single, host = self._dual, self._single, self._host_ip
        return dual, single, host

    def on_event(self, name, data=None) -> None:
        if name == "sys.stream" and isinstance(data, dict):
            with self._lock:
                try:
                    self._dual = max(0, int(data.get("dual_max_h", 0)))
                    self._single = max(0, int(data.get("single_max_h", 0)))
                except (TypeError, ValueError):
                    self._dual = self._single = 0
                self._at = time.monotonic()

    def inject(self, obj: str, method: str, args, peer_ip: str):
        """The caller's arguments with the caps it did not name, when the
        caller is not the USB host. Anything but a stream start, or an
        unusable argument bag, comes back as it was."""
        if (obj, method) != TARGET or not isinstance(args, dict):
            return args
        if "dual_max_h" in args and "single_max_h" in args:
            return args
        dual, single, host = self._current()
        if host and peer_ip == host:
            return args
        out = dict(args)
        out.setdefault("dual_max_h", dual)
        out.setdefault("single_max_h", single)
        return out
