"""BleClient — bleak-backed transparent pipe client with request/response
correlation by id, auto-discovery, and reconnection."""
from __future__ import annotations

import asyncio
import base64
import json
import itertools
import time
from collections import deque
from typing import Any, Optional

from bleak import BleakClient, BleakScanner

FF11_SVC = "0000ff11-0000-1000-8000-00805f9b34fb"
FF13_WRITE = "0000ff13-0000-1000-8000-00805f9b34fb"
FF12_NOTIFY = "0000ff12-0000-1000-8000-00805f9b34fb"
NAME_PREFIX = "regoggles"


class BleError(Exception):
    """A reply with code != 0: `status` is the HTTP status the pipe reports,
    `error` the envelope name (E_STATE, E_INVAL, ...), `message` the text."""

    def __init__(self, status: int, error: str, message: str) -> None:
        super().__init__("%s %s: %s" % (status, error, message) if message else "%s %s" % (status, error))
        self.status = status
        self.error = error
        self.message = message


def _unwrap(rsp: dict):
    """code 0 → the result (what HTTP returns under "result", a bare {r: …}
    list stays a list); otherwise raise BleError with the envelope."""
    if isinstance(rsp, dict) and rsp.get("code", 0) == 0:
        if "result" in rsp:
            return rsp["result"]
        if "r" in rsp:
            return rsp["r"]
        return {k: v for k, v in rsp.items() if k not in ("id", "code")}
    rsp = rsp if isinstance(rsp, dict) else {}
    raise BleError(int(rsp.get("status") or 500), str(rsp.get("error") or "E_INTERNAL"),
                   str(rsp.get("msg") or rsp.get("message") or ""))


# namespace → (object, method prefix): the pipe carries /v1/call only, so
# await c.system.info() is call_async("regoggles.system", "sys.info") and
# await c.wifi.sta.connect(ssid=..., psk=<key>) is
# call_async("regoggles.network.wifi", "wifi.sta.connect", {...}) — the same
# methods HTTP has, nothing else
_NAMESPACES = {
    "system": ("regoggles.system", "sys."), "camera": ("regoggles.camera", "camera."),
    "wifi": ("regoggles.network.wifi", "wifi."), "sensor": ("regoggles.sensor", "sensor."),
    "audio": ("regoggles.audio", "audio."), "input": ("regoggles.input", "input."),
    "capture": ("regoggles.capture", "capture."), "files": ("regoggles.files", "files."),
    "log": ("regoggles.log", "log."), "ota": ("regoggles.ota", "ota."),
    "bt": ("regoggles.bt", "bt."), "auth": ("regoggles.auth", "auth."),
    "discovery": ("regoggles.discovery", "discovery."), "api": ("regoggles.api", "api."),
}


class _Namespace:
    """Dot-chained call builder: c.system.info() →
    call("regoggles.system", "sys.info")."""
    __slots__ = ("_client", "_obj", "_method")

    def __init__(self, client: "BleClient", obj: str, method: str):
        self._client = client
        self._obj = obj
        self._method = method

    def __getattr__(self, name: str) -> "_Namespace":
        if name.startswith("_"):
            raise AttributeError(name)
        return _Namespace(self._client, self._obj, self._method + name)

    def __call__(self, **kwargs: Any):
        """Awaitable: `await c.system.info()` (a coroutine; the sync path is
        `c.call(...)` / `c.request(...)`)."""
        return self._client.call_async(self._obj, self._method.replace("_", "."), kwargs)


class BleClient:
    """One BLE connection, one pending-request map, asyncio-safe."""

    def __init__(self, address: str, on_event=None):
        self._address = address
        self._client: Optional[BleakClient] = None
        self._pending: dict[int, asyncio.Future] = {}
        self._frag: dict = {}        # ("id", n) / ("eid", n) → {seq: b64chunk}
        self._seq = itertools.count(1)
        self._lock = asyncio.Lock()
        # pushed events (events_start): on_event(name, data) if given, else
        # kept here (newest last, bounded)
        self.on_event = on_event
        self.events: deque = deque(maxlen=256)

    # ── discovery ──────────────────────────────────────────────────
    @classmethod
    async def discover(cls, timeout: float = 10) -> "BleClient":
        """Find the nearest reGoggles-* device and return a (disconnected) client."""
        devs = await BleakScanner.discover(timeout=timeout)
        for d in devs:
            if d.name and d.name.lower().startswith(NAME_PREFIX):
                return cls(d.address)
        raise ConnectionError("no reGoggles device found in BLE scan")

    @classmethod
    def discover_sync(cls, timeout: float = 10) -> "BleClient":
        return asyncio.run(cls.discover(timeout))

    # ── lifecycle ──────────────────────────────────────────────────
    async def connect(self, tries: int = 6) -> None:
        """Link until the GATT table is real: the companion answers service
        discovery intermittently (an empty table every other link), so a link
        without FF12/FF13 is dropped and retried."""
        if self._client and self._client.is_connected:
            return
        last = "no attempt"
        for _ in range(max(1, tries)):
            client = BleakClient(self._address)
            try:
                await client.connect()
                svcs = client.services
                chars = {c.uuid for s in svcs for c in s.characteristics}
                if {FF12_NOTIFY, FF13_WRITE} <= chars:
                    await client.start_notify(FF12_NOTIFY, self._on_notify)
                    self._client = client
                    return
                last = "GATT table empty"
            except Exception as e:  # noqa: BLE001 - link errors are retried
                last = "link: %s" % repr(e)[:60]
            try:
                await client.disconnect()
            except Exception:
                pass
            await asyncio.sleep(2.0)
        raise ConnectionError("%s — companion BLE service missing, retry" % last)

    async def disconnect(self) -> None:
        if self._client and self._client.is_connected:
            await self._client.disconnect()
        self._client = None

    async def __aenter__(self) -> "BleClient":
        await self.connect()
        return self

    async def __aexit__(self, *exc) -> None:
        await self.disconnect()

    # sync context manager for non-async code
    def __enter__(self) -> "BleClient":
        asyncio.run(self.connect())
        return self

    def __exit__(self, *exc) -> None:
        asyncio.run(self.disconnect())

    @property
    def connected(self) -> bool:
        return bool(self._client and self._client.is_connected)

    # ── request/response ───────────────────────────────────────────
    def _on_notify(self, _sender, data: bytearray) -> None:
        try:
            rsp = json.loads(data.decode(errors="replace"))
            # a reply carries "id"; a pushed event carries "event" (its
            # fragments "eid") — the two never share a key
            key = ("id", rsp.get("id")) if "id" in rsp else ("eid", rsp.get("eid"))
            if "seq" in rsp and "d" in rsp:
                acc = self._frag.setdefault(key, {})
                acc[rsp["seq"]] = rsp["d"]
                if len(acc) < int(rsp.get("total", 0)):
                    return
                raw = base64.b64decode("".join(acc[k] for k in sorted(acc)))
                del self._frag[key]
                rsp = json.loads(raw.decode(errors="replace"))
            if "event" in rsp and "id" not in rsp:
                self.events.append(rsp)
                if self.on_event is not None:
                    self.on_event(rsp["event"], rsp.get("data") or {})
                return
            fut = self._pending.pop(key[1], None)
            if fut and not fut.done():
                fut.set_result(rsp)
        except Exception:
            pass  # garbage from the pipe: never kill the notify handler

    async def request_async(self, m: str, p: dict | None = None,
                            timeout: float = 10) -> dict:
        """Send one JSON request and await its response.

        Serialized per connection: the WQ transparent pipe is a
        request/response walkie-talkie — two FF13 writes landing close
        together interleave on the UART into a corrupt line that btd
        drops, so BOTH callers then time out (bench 2026-11-17: the
        proxy's 15 s info refresher collided with every manual scan).
        One frame on the wire at a time; concurrent callers queue."""
        if not self.connected:
            await self.connect()
        async with self._lock:
            rid = next(self._seq)
            req = json.dumps({"m": m, "p": p or {}, "id": rid})
            fut: asyncio.Future = asyncio.get_event_loop().create_future()
            self._pending[rid] = fut
            try:
                await self._client.write_gatt_char(FF13_WRITE, req.encode(),
                                                   response=False)
                return await asyncio.wait_for(fut, timeout)
            finally:
                self._pending.pop(rid, None)

    def request(self, m: str, p: dict | None = None,
                timeout: float = 10) -> dict:
        """Synchronous request (runs its own event loop)."""
        return asyncio.run(self._ensure_loop(m, p, timeout))

    async def _ensure_loop(self, m, p, timeout):
        # if we already have a running loop (inside async context),
        # this will fail — use request_async() there
        return await self.request_async(m, p, timeout)

    # ── generic ubus passthrough ──────────────────────────────────
    async def call_async(self, obj: str, method: str,
                         args: dict | None = None):
        """One /v1/call: returns the method's result (unwrapped), raises
        BleError when the reply says code != 0."""
        return _unwrap(await self.request_async("POST /v1/call",
                                                {"object": obj, "method": method,
                                                 "args": args or {}}))

    def call(self, obj: str, method: str, args: dict | None = None):
        """Sync form (runs its own event loop; not usable inside async code)."""
        return _unwrap(self.request("POST /v1/call",
                                    {"object": obj, "method": method,
                                     "args": args or {}}))

    # ── events (bt.events): {"event", "data"} pushes, never on the pipe
    # without a subscription; imu.samples is never sent over BLE
    async def events_start(self, filter: list[str] | None = None) -> dict:
        args = {"on": True}
        if filter:
            args["filter"] = list(filter)
        return await self.bt.events(**args)

    async def events_stop(self) -> dict:
        return await self.bt.events(on=False)

    async def wait_event(self, pred, timeout: float = 5.0):
        """The next pushed event satisfying pred(event_dict) (None on timeout)."""
        t0 = asyncio.get_event_loop().time()
        seen = len(self.events)
        while True:
            while seen < len(self.events):
                ev = self.events[seen]
                seen += 1
                try:
                    if pred(ev):
                        return ev
                except Exception:
                    pass
            if asyncio.get_event_loop().time() - t0 >= timeout:
                return None
            await asyncio.sleep(0.05)

    # ── namespace sugar: one property per object ─────────────────


for _name, (_obj, _prefix) in _NAMESPACES.items():
    setattr(BleClient, _name,
            property(lambda self, o=_obj, p=_prefix: _Namespace(self, o, p)))
