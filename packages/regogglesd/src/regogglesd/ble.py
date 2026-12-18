"""BLE transparent-pipe bridge — /dev/wq_bt JSON <-> ubus, in-process.

The bridge rides inside regogglesd, so BLE goes through the SAME
UbusGateway as HTTP: one interpreter, the same connection pool, the same
argument typing, the same stale-objid re-resolution.

Contract (docs/api/ble-protocol.md): requests are JSON lines
{"m": "POST /v1/call", "p": {<the /v1/call body>}, "id": <any>}; replies
{"id", "code", ...}. Anything regogglesd does not have answers 404 E_NOENT
like HTTP.
in one frame when it fits the 508-byte notify budget, else FRAGMENTED
into {"id","seq","total","d":<base64>} frames the client reassembles
(code 2 stays only as a last-resort guard). The reader
thread must never die — garbage input, protocol abuse, ubus failures,
or a missing chardev are survived by construction ("不能死").

Events (bt.events {on, filter}): the bridge takes a seat at the same
EventBridge the WebSocket uses and pushes {"event","data"} lines to the
phone — one notify when it fits, else {"eid","seq","total","d"} fragments
(never interleaved with a reply). They go out through /dev/wq_evt (the
driver turns each write into a BT_CMD_IND) between replies, paced by the
same credits, and only while a central is connected (the driver's cached
bt_link). imu.samples never rides the pipe.
"""
from __future__ import annotations

import base64
import glob
import json
import os
import queue
import select
import threading
import time
from typing import Any, Optional

from regoggles.ubus_wire import UbusError

from .errors import rest_error
from .ubus import ArgError, LocalError
from .thermal import refusal

DEV = "/dev/wq_bt"
EVT_DEV = "/dev/wq_evt"
LINK_SYSFS = "/sys/bus/serial/drivers/wq7036/*/bt_link"   # the bound serdev's directory
MAX_RSP = 508
CHUNK_RAW = 300   # payload per fragment (envelope ≈40B + base64 overhead)
CREDITS_START = 4  # fragments we may send before the first credit comes back: the companion's controller
                   # hands out ~8 notify tokens, so never more than half may be ours unacknowledged
CREDIT_WAIT_S = 1.5
EVENTS_DEPTH = 32    # events waiting for the pipe; beyond it the oldest go (counted)
EVENTS_BURST = 4     # events between two requests at most: replies always come first
NEVER_ON_BLE = ("imu.samples",)   # 10 Hz sample batches: the pipe is not a stream


def error_fields(e: Any) -> dict:
    """The HTTP error envelope (status + name) in a BLE reply: a client
    tells 409 E_STATE from 400 E_INVAL without parsing prose. code stays 1."""
    if isinstance(e, UbusError):
        name, http = rest_error(e.status)
    elif isinstance(e, ArgError):
        name, http = "E_INVAL", 400
    elif isinstance(e, LocalError):
        name, http = e.error, e.status
    elif isinstance(e, ValueError):          # the bridge's own "unknown method"
        name, http = "E_NOENT", 404
    else:
        name, http = "E_INTERNAL", 500
    out = {"status": http, "error": name, "msg": (str(e) or repr(e))[:120]}
    if isinstance(e, LocalError):
        out.update(e.extra)                  # what the HTTP envelope carries too (a 409's reason)
    return out


class BleBridge:
    """One reader thread on the chardev; dispatch via the shared gateway."""

    def __init__(self, gateway, dev: str = DEV, events=None,
                 evt_dev: str = EVT_DEV, link_sysfs: str = LINK_SYSFS, thermal=None,
                 streamcap=None):
        self.gateway = gateway
        self.dev = dev
        self.events = events      # the EventBridge (None: no event subscription)
        self.thermal = thermal    # the policy's level (None: no thermal words on a 409)
        self.streamcap = streamcap   # puts the stream height cap into stream starts
        self.evt_dev = evt_dev
        self.link_sysfs = link_sysfs
        self.rx = 0
        self.tx = 0
        self.drops = 0            # garbage/unparseable lines survived
        self._stop = threading.Event()
        # events → phone: a seat at the EventBridge (set by bt.events) and a
        # self-pipe so the bridge thread leaves its select the moment one lands
        self._sub = None
        self._evt_fd = -1
        self._eid = 0
        self._link_path = None
        self.events_on = False
        self.event_filter: list = []
        self.events_sent = 0
        self.events_dropped = 0   # dropped: no link at the time, or queue overflow
        self._wake_r, self._wake_w = os.pipe()
        os.set_blocking(self._wake_w, False)
        # fragment flow control: the companion returns one credit per
        # notification the controller has taken ({"credit":1} up the pipe);
        # a fragment is written only with a credit, so its 16-slot downlink
        # FIFO never overflows and fragments move at link speed
        self.credits = CREDITS_START
        self.credit_waits = 0      # fragments that had to wait for a credit
        self.credit_timeouts = 0   # waits that ran out (no credits: paced)
        self._credit_cond = threading.Condition()
        self._deferred: list = []  # uplink lines read while waiting for credits

    # ── dispatch ──────────────────────────────────────────────────
    def dispatch(self, m: str, p: dict) -> dict:
        g = self.gateway
        if m == "POST /v1/call":
            # No token and no first-boot gate on this transport: the paired,
            # encrypted link is the credential (the password gate protects
            # the network side; a phone that paired owns the glasses)
            obj, meth = p.get("object", ""), p.get("method", "")
            args = p.get("args", {}) or {}
            if self.streamcap is not None:
                # the pipe is never the USB host: the cap applies
                args = self.streamcap.inject(obj, meth, args, "")
            r = g.call(obj, meth, args)
            # nested like the HTTP reply: merged at the top level, a result
            # field named id/code/msg/status/error would be clobbered
            return {"result": r} if isinstance(r, dict) else {"r": r}
        raise ValueError("unknown method: %s" % m)

    def _read(self, fd: int, timeout: float):
        """One chardev frame, or None after `timeout` s / when only the event
        wake-up fired (the reader and the fragment sender are the same
        thread: a credit can only be seen by reading while waiting for it)."""
        r, _, _ = select.select([fd, self._wake_r], [], [], timeout)
        if not r:
            return None
        if self._wake_r in r:
            try:
                os.read(self._wake_r, 256)
            except OSError:
                pass
        if fd not in r:
            return None
        try:
            return os.read(fd, 4096)
        except OSError:
            return None

    # ── events → phone ────────────────────────────────────────────
    def _wake(self) -> None:
        try:
            os.write(self._wake_w, b"\0")
        except OSError:
            pass

    def phone_connected(self) -> bool:
        """The driver's cached answer (companion BT system event), no UART
        round trip; unknown = assume connected."""
        if self._link_path is None:
            found = glob.glob(self.link_sysfs)
            if not found:
                return True
            self._link_path = found[0]
        try:
            with open(self._link_path) as f:
                return f.read().strip() != "disconnected"
        except OSError:
            self._link_path = None   # driver reloaded: look again next time
            return True

    def events_method(self, a: dict) -> dict:
        """regoggles.bt bt.events {on, filter}: the pipe's event subscription."""
        on = bool(a.get("on", False))
        pats = a.get("filter")
        if pats is not None and (not isinstance(pats, list)
                                 or not all(isinstance(x, str) and x for x in pats)):
            raise ArgError("argument 'filter' must be a list of patterns")
        if on:
            if self.events is None:
                raise LocalError(409, "E_STATE", "no event bridge in this gateway")
            self._open_evt()      # OSError → E_STATE: the driver has no event path
            self.unsubscribe_events()
            self._sub = self.events.subscribe(pats or ["*"], depth=EVENTS_DEPTH,
                                              on_offer=self._wake, exclude=NEVER_ON_BLE)
            self.events_on = True
            self.event_filter = list(pats or ["*"])
        else:
            self.unsubscribe_events()
        return {"on": self.events_on, "filter": list(self.event_filter),
                "excluded": list(NEVER_ON_BLE)}

    def _open_evt(self) -> int:
        if self._evt_fd < 0:
            self._evt_fd = os.open(self.evt_dev, os.O_WRONLY)
        return self._evt_fd

    def unsubscribe_events(self) -> None:
        if self._sub is not None:
            self.events.unsubscribe(self._sub)
            self._sub = None
        self.events_on = False
        self.event_filter = []

    def _event_frames(self, out: bytes) -> list[bytes]:
        if len(out) <= MAX_RSP:
            return [out]
        self._eid += 1
        enc = base64.b64encode(out).decode()
        total = (len(enc) + CHUNK_RAW - 1) // CHUNK_RAW
        return [json.dumps({"eid": self._eid, "seq": i, "total": total,
                            "d": enc[i * CHUNK_RAW:(i + 1) * CHUNK_RAW]},
                           separators=(",", ":")).encode()
                for i in range(total)]

    def _flush_events(self, fd: int) -> None:
        """Pending events → phone, between replies. A request that arrives
        meanwhile is kept for the next loop (replies first); with no
        central connected the queue is just drained (nothing can go out)."""
        sub = self._sub
        if sub is None:
            return
        try:
            evt_fd = self._open_evt()
        except OSError:
            evt_fd = -1             # driver reloaded and the node is gone for now
        if evt_fd < 0 or not self.phone_connected():
            n = 0
            while True:
                try:
                    if sub.queue.get_nowait() is not None:
                        n += 1
                except queue.Empty:
                    break
            sub.dropped = 0
            self.events_dropped += n
            return
        sent = 0
        while sent < EVENTS_BURST:
            try:
                item = sub.queue.get_nowait()
            except queue.Empty:
                break
            if item is None:
                continue
            if sub.dropped:
                self._send_frames(evt_fd, self._event_frames(json.dumps(
                    {"event": "ble.overflow", "data": {"dropped": sub.dropped}},
                    separators=(",", ":")).encode()))
                sub.dropped = 0
            name, data = item
            out = json.dumps({"event": name, "data": data},
                             separators=(",", ":"), default=str).encode()
            self._send_frames(evt_fd, self._event_frames(out))
            self.events_sent += 1
            sent += 1
            waiting = self._read(fd, 0)
            if waiting:
                self._deferred.append(waiting)
                break

    def _send_frames(self, fd: int, frames: list) -> None:
        """Fragments out, one credit each (single-frame messages too — the
        pool would drift up on every small reply otherwise)."""
        for fr in frames:
            if len(frames) > 1:
                if not self._take_credit(fd):
                    time.sleep(0.02)   # no credits coming back: pace instead
            else:
                with self._credit_cond:
                    if self.credits > 0:
                        self.credits -= 1
            try:
                os.write(fd, fr)
                self.tx += 1
            except OSError:
                time.sleep(0.5)
                break

    @staticmethod
    def _credit_of(raw) -> int:
        """0 unless the frame is a credit line {"credit":n}."""
        try:
            req = json.loads(raw.decode(errors="replace"))
            if isinstance(req, dict) and "credit" in req and "m" not in req:
                return max(0, int(req.get("credit", 0)))
        except Exception:
            pass
        return 0

    def _take_credit(self, fd: int) -> bool:
        """Wait for a fragment credit (the companion's notify-done). False
        on timeout: an older companion firmware sends none — pace instead.
        Uplink lines that arrive meanwhile are kept for the main loop."""
        with self._credit_cond:
            if self.credits > 0:
                self.credits -= 1
                return True
            self.credit_waits += 1
            deadline = time.monotonic() + CREDIT_WAIT_S
            while True:
                raw = self._read(fd, 0.05)
                if raw is not None:
                    n = self._credit_of(raw)
                    if n:
                        self.credits = min(CREDITS_START, self.credits + n)
                    else:
                        self._deferred.append(raw)
                if self.credits > 0:
                    self.credits -= 1
                    return True
                if time.monotonic() >= deadline:
                    self.credit_timeouts += 1
                    return False

    # ── bulletproof reader loop ─────────────────────────────────────
    def _run(self) -> None:
        fd = -1
        while not self._stop.is_set():
            if fd < 0:
                try:
                    fd = os.open(self.dev, os.O_RDWR)
                except OSError:
                    time.sleep(2)      # driver not up (yet): retry
                continue
            if self._deferred:
                raw = self._deferred.pop(0)
            else:
                self._flush_events(fd)
                raw = self._read(fd, 0.2)
            if not raw:
                continue
            self.rx += 1
            rid: Any = 0
            t0 = time.monotonic()
            try:
                req = json.loads(raw.decode(errors="replace"))
                if not isinstance(req, dict):
                    self.drops += 1
                    continue           # phone test chars / noise
                if "credit" in req and "m" not in req:
                    with self._credit_cond:
                        self.credits = min(CREDITS_START, self.credits + max(0, int(req.get("credit", 0))))
                    continue
                m = req.get("m", "")
                p = req.get("p", {})
                if not isinstance(p, dict):
                    p = {}
                rid = req.get("id", 0)
                if not isinstance(rid, (int, str)):
                    rid = 0
                if not isinstance(m, str) or not m:
                    continue
            except Exception:
                self.drops += 1
                continue
            shown = dict(p)
            for k in ("psk", "password", "old", "new"):
                if k in shown:
                    shown[k] = "***"        # the wire log must not carry secrets
            print("[ble →] rx#%d id=%s %s %s" % (self.rx, rid, m,
                  json.dumps(shown, separators=(",", ":"), default=str)[:160]),
                  flush=True)
            try:
                body = self.dispatch(m, p)
                if not isinstance(body, dict):
                    body = {"r": body}
                # a body may carry its OWN "id" (sensor.calib.status
                # returns the IMU id) — the request id must win or the
                # client waits forever (bench 2026-11-23: first console call
                # wedged the whole serial queue)
                rsp: dict = {"id": rid, "code": 0}
                rsp.update(body)
                rsp["id"] = rid
            except Exception as e:
                rsp = {"id": rid, "code": 1, **error_fields(e)}
                if (isinstance(e, UbusError) and e.status == 6
                        and (p or {}).get("object") == "regoggles.auth"
                        and (p or {}).get("method") == "auth.login"):
                    # a wrong password is not a role problem (same words as HTTP)
                    rsp.update({"status": 401, "msg": "bad credentials"})
                if self.thermal is not None and rsp.get("reason") is None:
                    # refused by the thermal policy: same words and reason as HTTP
                    msg, extra = refusal((p or {}).get("object", ""), (p or {}).get("method", ""),
                                         rsp.get("status", 0), self.thermal)
                    if extra:
                        rsp.update(extra)
                        rsp["msg"] = msg
            try:
                out = json.dumps(rsp, separators=(",", ":"),
                                 default=str).encode()
            except Exception:
                out = json.dumps({"id": rid, "code": 3,
                                  "msg": "serialize failed"},
                                 separators=(",", ":")).encode()
            print("[ble ←] id=%s code=%s %dB %dms%s" % (
                  rid, rsp.get("code"), len(out),
                  int((time.monotonic() - t0) * 1000),
                  (" frag=%d" % max(1, (len(out) + CHUNK_RAW - 1) // CHUNK_RAW))
                  if len(out) > MAX_RSP else ""), flush=True)
            if rsp.get("code") not in (0, None):
                print("[ble ←]    msg=%s" % rsp.get("msg"), flush=True)
            self._send_frames(fd, self._frames(rid, out))

    @staticmethod
    def _frames(rid: Any, out: bytes) -> list[bytes]:
        """Single frame when it fits; else base64 fragments the client
        reassembles (chunks are cut on the encoded stream, never inside
        a UTF-8 sequence)."""
        if len(out) <= MAX_RSP:
            return [out]
        enc = base64.b64encode(out).decode()
        total = (len(enc) + CHUNK_RAW - 1) // CHUNK_RAW
        return [json.dumps({"id": rid, "seq": i, "total": total,
                            "d": enc[i * CHUNK_RAW:(i + 1) * CHUNK_RAW]},
                           separators=(",", ":")).encode()
                for i in range(total)]

    def start(self) -> None:
        threading.Thread(target=self._run, daemon=True,
                         name="ble-bridge").start()

    def status(self) -> dict:
        """The pipe's counters (rides on bt.status as `bridge`)."""
        try:
            os.stat(self.dev)
            up = True
        except OSError:
            up = False
        return {"open": up, "rx": self.rx, "tx": self.tx,
                "garbage_dropped": self.drops,
                "credits": self.credits, "credit_waits": self.credit_waits,
                "credit_timeouts": self.credit_timeouts,
                "events": {"on": self.events_on, "filter": list(self.event_filter),
                           "sent": self.events_sent, "dropped": self.events_dropped,
                           "queued": 0 if self._sub is None else self._sub.queue.qsize()}}


_bridge: Optional[BleBridge] = None


def start_ble_bridge(gateway, events=None, thermal=None, streamcap=None) -> Optional[BleBridge]:
    """Start the in-process BLE bridge unless disabled or node-absent.

    The reader retries opening the chardev, so a driver that shows up
    after regogglesd still gets bridged. `events` is the daemon's
    EventBridge: bt.events takes a seat at it."""
    global _bridge
    if os.environ.get("REGOGGLESD_NO_BLE") == "1":
        return None
    _bridge = BleBridge(gateway, events=events, thermal=thermal, streamcap=streamcap)
    _bridge.start()
    return _bridge


def ble_bridge() -> Optional[BleBridge]:
    return _bridge
