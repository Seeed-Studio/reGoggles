"""ubus→WebSocket / BLE event bridge.

One dedicated ubus connection subscribes to `*` and fans every event out to
subscriber queues. Per-subscriber: fnmatch patterns, a bounded drop-oldest
queue (a slow WS client drops events, it never grows daemon memory or blocks
the bus reader), and a dropped counter surfaced in the session's own frames.

If the bus connection dies, subscribers are closed (their clients reconnect
fresh) and the bridge retries in the background — a wedged ubusd must not
take the HTTP path down with it.
"""
from __future__ import annotations

import fnmatch
import queue
import threading
import time
from typing import Optional

from regoggles.ubus_wire import UbusConnection, UbusError


class Subscriber:
    """One client's seat at the bridge (a WS session or the BLE pipe):
    patterns + bounded queue. `on_offer` wakes a consumer that does not
    block on the queue itself (the BLE bridge selects on its chardev);
    names in `exclude` never match, whatever the patterns say."""

    def __init__(self, patterns: list[str], depth: int = 64,
                 on_offer=None, exclude: tuple = ()) -> None:
        self.patterns = patterns or ["*"]
        self.exclude = set(exclude)
        self.queue: queue.Queue = queue.Queue(maxsize=depth)
        self.dropped = 0
        self.closed = threading.Event()
        self.on_offer = on_offer

    def matches(self, name: str) -> bool:
        if name in self.exclude:
            return False
        return any(fnmatch.fnmatch(name, p) for p in self.patterns)

    def offer(self, name: str, data: dict) -> None:
        """Non-blocking put; a full queue drops the OLDEST event."""
        item = (name, data)
        while True:
            try:
                self.queue.put_nowait(item)
                if self.on_offer is not None:
                    try:
                        self.on_offer()
                    except Exception:
                        pass
                return
            except queue.Full:
                try:
                    self.queue.get_nowait()
                    self.dropped += 1
                except queue.Empty:  # raced with the draining writer thread
                    continue


class EventBridge:
    """Fan ubus events out to subscribers from a dedicated connection."""

    def __init__(self, sock_path: Optional[str] = None,
                 poll_s: float = 0.5, reconnect_s: float = 1.0) -> None:
        self._path = sock_path
        self._poll_s = poll_s
        self._reconnect_s = reconnect_s
        self._subs: list[Subscriber] = []
        self._hooks: list = []          # bus-event observers (in-process)
        self._lock = threading.Lock()
        self._stop = threading.Event()
        self._thread: Optional[threading.Thread] = None

    def add_hook(self, fn) -> None:
        """Observe every bus event (called on the bridge thread)."""
        self._hooks.append(fn)

    # ── lifecycle ───────────────────────────────────────────────────
    def start(self) -> None:
        if self._thread is None:
            self._thread = threading.Thread(target=self._run, daemon=True,
                                            name="event-bridge")
            self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        self._close_all()

    # ── subscription management (called from WS session threads) ────
    def subscribe(self, patterns: list[str], depth: int = 64,
                 on_offer=None, exclude: tuple = ()) -> Subscriber:
        sub = Subscriber(patterns, depth, on_offer, exclude)
        with self._lock:
            self._subs.append(sub)
        return sub

    def unsubscribe(self, sub: Subscriber) -> None:
        sub.closed.set()
        with self._lock:
            if sub in self._subs:
                self._subs.remove(sub)

    # ── bridge thread ───────────────────────────────────────────────
    def _run(self) -> None:
        while not self._stop.is_set():
            try:
                conn = UbusConnection(self._path, timeout=5.0)
                conn.register_events("*")
                # events(timeout=...) yields the poll window then returns
                # normally — re-enter on the SAME connection (reconnecting
                # per window would drop events and churn the bus)
                while not self._stop.is_set():
                    for name, data in conn.events(timeout=self._poll_s):
                        if self._stop.is_set():
                            break
                        for hook in self._hooks:
                            try:
                                hook(name, data)
                            except Exception:
                                pass
                        self._fanout(name, data)
                conn.close()
            except (UbusError, OSError, ConnectionError):
                # bus gone (or ubusd restarting): close clients so they see a
                # clean end instead of a silent stall, then back off and retry
                self._close_all()
                self._stop.wait(self._reconnect_s)

    def publish_local(self, name: str, data: dict) -> None:
        """Fan a synthetic event (generated in this daemon, not from the
        bus) out to subscribers — same path and semantics as bus events."""
        self._fanout(name, data)

    def _fanout(self, name: str, data: dict) -> None:
        with self._lock:
            subs = list(self._subs)
        for sub in subs:
            if not sub.closed.is_set() and sub.matches(name):
                sub.offer(name, data)

    def _close_all(self) -> None:
        with self._lock:
            subs = list(self._subs)
        for sub in subs:
            sub.closed.set()
            # wake every writer loop with a sentinel so sessions exit promptly
            sub.queue.put_nowait(None)
