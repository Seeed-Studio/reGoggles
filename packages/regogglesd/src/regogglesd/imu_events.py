"""Continuous IMU streaming over the /v1/events WebSocket.

Bridges sensord's UDS record streams (sensor.stream.start, duration=0 =
unbounded) into `imu.samples` events: one event per ~100 ms batch per IMU,
each sample a compact [ts_ns, ax, ay, az, gx, gy, gz] row in the units of
sensor.imu.read (g and dps): sensord's stream carries s16 counts (±2 g:
1 g = 16384; ±250 dps: 1 dps = 131.07) and this bridge scales them.

The IMUs are independent: each one has its own lease and thread, so both
can be live at once. sensor.live.start {"id":0,"odr":240} over /v1/call
starts (or restarts) that IMU's stream, sensor.live.stop {"id":0} stops
that IMU, without an id it stops every one; the reply names the IMUs
that are live afterwards (`live: [ids]`). An IMU whose lease is taken
elsewhere is an error (the daemon's own status), not a silent no. A
broken sensord/UDS pipe stops its own bridge and emits imu.live
{"on":false,"id":n} so pages drop that IMU out of live mode cleanly.
"""
from __future__ import annotations

import socket
import struct
import threading
import time
from typing import Callable

from regoggles.ubus_wire import (UBUS_STATUS_NOT_FOUND, UbusConnection,
                                 UbusError)

from .errors import rest_error
from .ubus import LocalError

_HDR = struct.Struct("<BBHIIQ")   # magic, version, stream_id, seq, frame_index, ts
assert _HDR.size == 20
_ROW = struct.Struct("<7h")
ACC_LSB_PER_G = 16384.0
GYRO_LSB_PER_DPS = 131.07

BATCH_S = 0.1
START_WAIT_S = 3.0


def _ubus(method, args=None):
    conn = UbusConnection(timeout=5.0)
    try:
        objid = conn.lookup("regoggles.sensor")
        if objid is None:
            raise UbusError(UBUS_STATUS_NOT_FOUND, "regoggles.sensor is not on the bus")
        return conn.invoke(objid, method, args or {})
    finally:
        conn.close()


class ImuStream:
    """One IMU's sensord lease, bridged into imu.samples until stopped."""

    def __init__(self, bridge, imu_id: int, odr: int,
                 on_exit: Callable[[int], None]) -> None:
        self.bridge = bridge
        self.imu_id = imu_id
        self.odr = odr
        self.session_id = 0
        self.rate_hz = 0.0
        self.error = ""              # set by start(), read once it returns
        self.exc: Exception | None = None
        self._on_exit = on_exit
        self._stop = threading.Event()
        self._started = threading.Event()
        self._thread = threading.Thread(target=self._run, daemon=True,
                                        name="imu-live-%d" % imu_id)

    def start(self) -> bool:
        self._thread.start()
        self._started.wait(START_WAIT_S)
        if self.error:
            self._finish()
            return False
        return True

    def stop(self) -> None:
        self._stop.set()
        if self._thread.is_alive():
            # the lease has to be released before sensord can grant it again
            self._thread.join(START_WAIT_S)

    def _finish(self) -> None:
        self._on_exit(self.imu_id)

    def _run(self) -> None:
        imu, odr = self.imu_id, self.odr
        sock = None
        try:
            st = _ubus("sensor.stream.start",
                       {"id": imu, "odr_hz": odr, "duration": 0})
            self.session_id = st.get("session_id", 0)
            sock = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
            sock.settimeout(2.0)
            sock.connect(st["uds_path"])
        except Exception as e:       # any startup failure must reach the page
            self.error = str(e)
            self.exc = e
            self.bridge.publish_local("imu.live",
                                      {"on": False, "id": imu, "error": self.error})
            self._started.set()
            return
        self._started.set()           # the caller's reply waits for this
        self.bridge.publish_local("imu.live",
                                  {"on": True, "id": imu, "odr": odr})
        batch: list = []
        sent = 0
        t_win = time.monotonic()
        t_rate = t_win
        try:
            while not self._stop.is_set():
                try:
                    pkt = sock.recv(4096)
                except socket.timeout:
                    continue
                if not pkt or len(pkt) < _HDR.size + _ROW.size:
                    continue
                _, _, _, _, _, ts = _HDR.unpack_from(pkt, 0)
                gx, gy, gz, ax, ay, az, _t = _ROW.unpack_from(pkt, _HDR.size)
                batch.append([ts, round(ax / ACC_LSB_PER_G, 4), round(ay / ACC_LSB_PER_G, 4),
                              round(az / ACC_LSB_PER_G, 4), round(gx / GYRO_LSB_PER_DPS, 2),
                              round(gy / GYRO_LSB_PER_DPS, 2), round(gz / GYRO_LSB_PER_DPS, 2)])
                now = time.monotonic()
                if now - t_win >= BATCH_S and batch:
                    self.bridge.publish_local("imu.samples",
                                              {"id": imu, "count": len(batch),
                                               "samples": batch})
                    sent += len(batch)
                    batch = []
                    t_win = now
                    if now - t_rate >= 2.0:
                        self.rate_hz = round(sent / (now - t_rate), 1)
                        sent = 0
                        t_rate = now
        except OSError:
            pass
        finally:
            try:
                if sock is not None:
                    sock.close()
            except OSError:
                pass
            # stop takes the SESSION id, not the imu id (the lease is
            # per IMU: a leaked session blocks that IMU's next start)
            try:
                _ubus("sensor.stream.stop", {"session_id": self.session_id})
            except (UbusError, OSError):
                pass
            self.bridge.publish_local("imu.live", {"on": False, "id": imu})
            self._finish()


class ImuLive:
    """sensor.live.start / stop: one stream per IMU."""

    def __init__(self, bridge) -> None:
        self.bridge = bridge
        self._lock = threading.Lock()
        self._streams: dict[int, ImuStream] = {}

    def live(self) -> list[int]:
        with self._lock:
            return sorted(self._streams)

    def _drop(self, imu_id: int) -> None:
        with self._lock:
            self._streams.pop(imu_id, None)

    def stop(self, imu_id: int | None = None) -> dict:
        """One IMU, or every live IMU when imu_id is None."""
        with self._lock:
            if imu_id is None:
                olds = list(self._streams.values())
                self._streams.clear()
            else:
                olds = [self._streams.pop(imu_id)] if imu_id in self._streams else []
        for st in olds:
            st.stop()                # outside the lock: it joins a thread
        return {"live": self.live()}

    def start(self, imu_id: int = 0, odr: int = 240) -> dict:
        """(Re)start one IMU's live stream; a refused lease is the
        daemon's error, with its HTTP status."""
        self.stop(imu_id)
        st = ImuStream(self.bridge, imu_id, odr, self._drop)
        with self._lock:
            self._streams[imu_id] = st
        if not st.start():
            name, http = ("E_UNAVAILABLE", 502)
            msg = st.error
            if isinstance(st.exc, UbusError):
                name, http = rest_error(st.exc.status)
                msg = st.exc.msg or st.error
            raise LocalError(http, name, msg)
        return {"id": imu_id, "odr": odr, "live": self.live()}
