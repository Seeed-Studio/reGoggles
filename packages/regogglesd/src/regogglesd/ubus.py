"""reGogglesd's ubus session: lazy connect, lookup cache, connection pool.

A small pool of UbusConnections — one socket per in-flight invoke. The
original single locked connection serialized EVERY call behind the
slowest one: a deferred wifi.scan (up to ~20 s) or a sta connect (tens
of seconds) froze the console's status poller and every other page
action behind it (board 2026-10-09: "sync time from browser" stuck
behind a scan). Pool lanes keep fast calls fast while a slow method
holds only its own socket. The event bridge keeps its dedicated
connection, as before.

Failure policy per connection, deliberately simple — no transparent
retries:
  - ubusd unreachable at connect time -> UbusError(CONNECTION_FAILED)
  - invoke timeout -> THAT connection dropped, UbusError(TIMEOUT); the
    next call reconnects lazily (a timed-out call may still be executing
    service-side, so replaying it would double-apply
    stream.start/sys.reboot)
  - lookup cache is invalidated on NOT_FOUND/METHOD_NOT_FOUND and
    re-resolved once (a service restart re-registers its object with a
    new objid; objids are bus-global, safe to share across lanes)
"""
from __future__ import annotations

import socket
import threading
from typing import Optional

from regoggles.ubus_wire import (
    UBUS_STATUS_CONNECTION_FAILED,
    UBUS_STATUS_METHOD_NOT_FOUND,
    UBUS_STATUS_NOT_FOUND,
    UBUS_STATUS_TIMEOUT,
    UbusConnection,
    UbusError,
)

_STALE = (UBUS_STATUS_NOT_FOUND, UBUS_STATUS_METHOD_NOT_FOUND)
# blobmsg type -> the JSON name a client sees in the manifest
_JSON_TYPE = {0: "any", 1: "array", 2: "object", 3: "string", 4: "int",
              5: "int", 6: "int", 7: "bool", 8: "double"}
_JSON_KIND = {"array": (list,), "object": (dict,), "string": (str,),
              "bool": (bool,), "double": (int, float), "int": (int,)}
_ARTICLE = {"array": "a list", "object": "an object", "string": "a string",
            "bool": "true or false", "double": "a number", "int": "an integer"}


class ArgError(Exception):
    """An argument of the wrong JSON type (400 E_INVAL)."""


def check_args(sig: Optional[dict], args: dict) -> None:
    """Typed arguments are checked HERE for every method — daemon or
    gateway-owned — against the signature the device publishes in the
    manifest. A wrong JSON type is a 400, never a silently ignored argument
    (an untyped C policy reads the first byte of whatever arrives: {on: 1}
    used to read as off). "any" and unknown names pass; null = not given."""
    if not sig:
        return
    for name, kind in sig.items():
        v = args.get(name)
        if v is None or kind == "any":
            continue
        if kind == "bool":
            ok = isinstance(v, bool)
        elif kind in ("int", "double"):      # JSON true is not a number here
            ok = isinstance(v, _JSON_KIND[kind]) and not isinstance(v, bool)
        else:
            ok = isinstance(v, _JSON_KIND[kind])
        if not ok:
            raise ArgError("argument '%s' must be %s" % (name, _ARTICLE[kind]))


class LocalError(Exception):
    """A gateway-owned method's error, same envelope shape as a ubus one:
    (HTTP status, error name, message) — no ubus status to carry. `extra`
    holds what else the envelope should say (a 409's `reason`)."""

    def __init__(self, status: int, error: str, message: str = "",
                 extra: Optional[dict] = None) -> None:
        self.status = status
        self.error = error
        self.message = message
        self.extra = extra or {}
        super().__init__(message or error)


class _Lane:
    """One pooled connection plus its lifecycle state."""

    def __init__(self, conn: UbusConnection) -> None:
        self.conn = conn
        self.dead = False


class UbusGateway:
    """Thread-safe call path into ubus for the HTTP connection threads."""

    def __init__(self, sock_path: Optional[str] = None, timeout: float = 5.0,
                 pool_size: int = 4) -> None:
        self._path = sock_path
        self._timeout = timeout
        self._pool_size = max(1, pool_size)
        self._cond = threading.Condition()
        self._lanes: list[_Lane] = []      # idle lanes, reusable
        self._inflight = 0
        self._objids: dict[str, int] = {}
        self._cache_lock = threading.Lock()
        self._local: dict[tuple[str, str], tuple] = {}   # gateway-owned methods
        self._sigs: dict[str, dict] = {}      # object → {method: {arg: json type}}
        self._post: dict[tuple[str, str], object] = {}   # reply decorators

    @property
    def path(self) -> Optional[str]:
        return self._path

    def _new_conn(self) -> UbusConnection:
        try:
            return UbusConnection(self._path, self._timeout)
        except (FileNotFoundError, ConnectionRefusedError, ConnectionError,
                OSError) as e:
            raise UbusError(UBUS_STATUS_CONNECTION_FAILED,
                            f"ubusd unreachable: {e}") from e

    def _acquire(self) -> _Lane:
        """Take an idle lane, or open a new one while under the pool cap;
        wait for a lane when the pool is fully busy."""
        with self._cond:
            while True:
                if self._lanes:
                    return self._lanes.pop()
                if self._inflight < self._pool_size:
                    self._inflight += 1
                    break
                self._cond.wait()
        # create outside the lock — connect can take its timeout
        try:
            return _Lane(self._new_conn())
        except UbusError:
            with self._cond:
                self._inflight -= 1
                self._cond.notify()
            raise

    def _release(self, lane: _Lane) -> None:
        with self._cond:
            if lane.dead:
                self._inflight -= 1
            else:
                self._lanes.append(lane)
            self._cond.notify()

    def _resolve(self, conn: UbusConnection, obj: str) -> int:
        objid = conn.lookup(obj)
        if objid is None:
            # not cached and not on the bus: a plain NOT_FOUND (no retry —
            # absent services are a normal state, not an error to paper over)
            raise UbusError(UBUS_STATUS_NOT_FOUND, f"object not found: {obj}")
        with self._cache_lock:
            self._objids[obj] = objid
        return objid

    def _cached_objid(self, obj: str) -> Optional[int]:
        with self._cache_lock:
            return self._objids.get(obj)

    def _forget(self, obj: str) -> None:
        with self._cache_lock:
            self._objids.pop(obj, None)
        self._sigs.pop(obj, None)            # a restarted daemon may differ

    def _signature(self, obj: str) -> dict:
        """{method: {arg: json type}} as the owning daemon declares it."""
        hit = self._sigs.get(obj)
        if hit is not None:
            return hit
        raw = None
        try:
            lane = self._acquire()
            try:
                raw = lane.conn.lookup_signatures(obj).get(obj, {})
            except (UbusError, socket.timeout, ConnectionError, OSError):
                lane.dead = True
            finally:
                self._release(lane)
        except UbusError:
            pass
        sig = {m: {a: _JSON_TYPE.get(t, "any") for a, t in (a_ or {}).items()}
               for m, a_ in (raw or {}).items()}
        if raw is not None:
            self._sigs[obj] = sig
        return sig

    def objects(self) -> list[str]:
        """All object paths on the bus (manifest presence probes)."""
        lane = self._acquire()
        try:
            return lane.conn.list_objects()
        except (ConnectionError, OSError):
            lane.dead = True
            raise
        finally:
            self._release(lane)

    def send_event(self, name: str, data: Optional[dict] = None) -> None:
        """Publish an event on the bus. Used by the agent plane to
        surface webhook diagnoses back as `agent.diagnosis` events so
        the console's live event feed (and anything else on the bus)
        sees them."""
        lane = self._acquire()
        try:
            lane.conn.send_event(name, data or {})
        except (ConnectionError, OSError):
            lane.dead = True
            raise
        finally:
            self._release(lane)

    def add_local(self, obj: str, method: str, handler, args: Optional[dict] = None) -> None:
        """Register a gateway-owned method. It lives in this process (file
        library, event taps, the BLE bridge), so it is not on the bus —
        but answers through the same call() as every daemon object, which
        is what lets HTTP and BLE reach it alike."""
        self._local[(obj, method)] = (handler, args or {})

    def add_post(self, obj: str, method: str, decorate) -> None:
        """Register a reply decorator for a method: what lives in this
        process is added to a daemon's answer (the BLE pipe counters on
        bt.status), so every transport sees the same shape."""
        self._post[(obj, method)] = decorate

    def _decorated(self, obj: str, method: str, result):
        decorate = self._post.get((obj, method))
        return decorate(result) if decorate and isinstance(result, dict) else result

    def signatures(self) -> dict[str, dict[str, dict[str, str]]]:
        """Live API surface {object: {method: {arg: type}}} — the bus
        objects under regoggles.* plus the gateway-owned methods. An
        unreachable bus yields only the local part, never an error."""
        out: dict[str, dict[str, dict[str, str]]] = {}
        sigs: dict = {}
        try:
            lane = self._acquire()
            try:
                sigs = lane.conn.lookup_signatures("regoggles.*")
            except (UbusError, socket.timeout, ConnectionError, OSError):
                lane.dead = True
            finally:
                self._release(lane)
        except UbusError:
            pass                      # bus unreachable: local part only
        for obj, sig in sigs.items():
            out[obj] = {m: {a: _JSON_TYPE.get(t, "int") for a, t in (args or {}).items()}
                        for m, args in sig.items()}
        for (obj, method), (_h, args) in self._local.items():
            out.setdefault(obj, {})[method] = dict(args)
        return out

    def call(self, obj: str, method: str, args: Optional[dict] = None) -> dict:
        args = args or {}
        local = self._local.get((obj, method))
        if local is not None:
            check_args(local[1], args)
            return self._decorated(obj, method, local[0](args))
        check_args(self._signature(obj).get(method), args)
        lane = self._acquire()
        try:
            objid = self._cached_objid(obj)
            if objid is None:
                try:
                    objid = self._resolve(lane.conn, obj)
                except UbusError:
                    # gateway-owned object, unknown method: the object is
                    # not on the bus at all, so the bus only says NOT_FOUND
                    if any(o == obj for o, _m in self._local):
                        raise UbusError(
                            UBUS_STATUS_METHOD_NOT_FOUND,
                            f"no such method: {obj}.{method}") from None
                    raise
            try:
                return self._decorated(obj, method,
                                       lane.conn.invoke(objid, method, args or {}))
            except UbusError as e:
                if e.status in _STALE and self._cached_objid(obj) is not None:
                    # cached objid went stale (service restarted):
                    # re-resolve once
                    self._forget(obj)
                    fresh = self._resolve(lane.conn, obj)
                    if fresh != objid:
                        return self._decorated(obj, method,
                                               lane.conn.invoke(fresh, method, args or {}))
                raise
            except socket.timeout as e:
                lane.dead = True
                raise UbusError(UBUS_STATUS_TIMEOUT,
                                f"ubus invoke timed out after {self._timeout}s") from e
            except (ConnectionError, OSError) as e:
                lane.dead = True
                raise UbusError(UBUS_STATUS_CONNECTION_FAILED,
                                f"ubus connection lost: {e}") from e
        finally:
            self._release(lane)
