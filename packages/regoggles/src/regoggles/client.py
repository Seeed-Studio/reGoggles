"""regoggles.Client — the SDK surface. Method bodies forward to a transport:
MockTransport for pure host tests, _UbusTransport (pure-Python wire client,
regoggles.ubus_wire) against the real ubusd on-device or tools/mock_ubusd.py
on the host, _RestTransport against reGogglesd off-device.

Namespace properties map 1:1 to ubus objects (g.camera.snapshot -> regoggles.camera.snapshot).
This keeps the surface stable so host unit tests can pin the contract early.
"""
from __future__ import annotations
from typing import Any, Iterator, Optional

from regoggles.ubus_wire import RestError


class Transport:
    """Abstract control-plane transport. call(obj, method, args) -> dict."""

    def call(self, obj: str, method: str, args: dict | None = None) -> dict:
        raise NotImplementedError

    def discover(self) -> dict:
        raise NotImplementedError

    def events(self, filter: str | list[str] | None = None) -> Iterator[dict]:
        raise NotImplementedError


class MockTransport(Transport):
    """In-process transport for host unit tests. Returns deterministic stubs."""

    def __init__(self) -> None:
        self.calls: list[tuple[str, str, dict]] = []

    def call(self, obj: str, method: str, args: dict | None = None) -> dict:
        self.calls.append((obj, method, args or {}))
        return {"ok": True, "service": obj.split(".")[-1], "method": method, "mock": True}

    def discover(self) -> dict:
        # Capability-manifest top-level shape (docs/api/objects/api.md).
        return {
            "schema_version": 1,
            "device": {"model": "reGoggles", "hw_version": "EVT2",
                        "fw_version": "0.1.0", "serial": "mock",
                        "capabilities": ["camera", "imu", "audio", "extension"]},
            "streams": {},
            "sync": {"master_clock": "clock_boottime", "anchor": "xvs_counter"},
            "calibration": {},
            "transports": {},
            "extensions": [],
        }

    def events(self, filter=None) -> Iterator[dict]:
        return iter([])


class Namespace:
    """A ubus namespace (e.g. ``camera`` -> ``regoggles.camera``). Forwards attribute
    access to ``transport.call``. ``g.camera.snapshot(dual=True)`` -> call('regoggles.camera', 'snapshot', {dual:True})."""

    __slots__ = ("_transport", "_obj")

    def __init__(self, transport: Transport, obj: str) -> None:
        self._transport = transport
        self._obj = obj

    def __getattr__(self, method: str) -> Any:
        if method.startswith("_"):
            raise AttributeError(method)

        def _call(**kwargs: Any) -> dict:
            return self._transport.call(self._obj, method.replace("_", "."), kwargs)

        return _call


class Client:
    """reGoggles device client.

    On-device:  ``Client()``                        -> ubus unix socket
    Off-device: ``Client(host='192.168.9.1')``      -> HTTP REST (+ mDNS discovery)
    Host test:  ``Client(transport=MockTransport())``
    """

    def __init__(
        self,
        host: Optional[str] = None,
        port: int = 80,
        transport: Optional[Transport] = None,
        token: Optional[str] = None,
        timeout: float = 20.0,
    ) -> None:
        if transport is not None:
            self._t: Transport = transport
        elif host is not None:
            self._t = _RestTransport(host, port, token, timeout=timeout)
        else:
            self._t = _UbusTransport()

    def login(self, user: str, password: str) -> dict:
        """HTTP only: auth.login through /v1/call (the one public method);
        the token it returns is sent with every following call."""
        session = self.call("regoggles.auth", "auth.login",
                            {"user": user, "password": password})
        self._t.token = session.get("token", "")   # type: ignore[attr-defined]
        return session

    def call(self, obj: str, method: str, args: dict | None = None) -> dict:
        """Generic passthrough to any regoggles.* ubus object — the
        transparent-pipe bridge (btd) and SDK users need one entry that
        does not depend on a pre-declared namespace."""
        return self._t.call(obj, method, args)

    def discover(self) -> dict:
        return self._t.discover()

    def upload_firmware(self, path: str) -> dict:
        """Phase 1 of two-phase OTA: stream a `.swu` to the device
        (spool + sha256, NO install). Returns {path, sha256, size}; confirm
        with ``g.ota.ota_install_local(path=...)``, review via
        ``g.ota.ota_list_local()``. REST transport only — on-device the
        file is already local, call ota directly."""
        upload = getattr(self._t, "upload", None)
        if upload is None:
            raise NotImplementedError(
                "upload_firmware needs the REST transport (Client(host=…))")
        return upload(path)

    def download_file(self, session_id: str, name: str, dest: str) -> int:
        """Download one file from a capture/photo session via HTTP (REST only).
        Returns bytes written."""
        dl = getattr(self._t, "download_file", None)
        if dl is None:
            raise NotImplementedError("download_file needs the REST transport (Client(host=...))")
        return dl(session_id, name, dest)

    def download_support_bundle(self, dest: str) -> int:
        """Download /v1/log/bundle ZIP via HTTP (REST only). Returns bytes written."""
        dl = getattr(self._t, "download_path", None)
        if dl is None:
            raise NotImplementedError("download_support_bundle needs the REST transport (Client(host=...))")
        return dl("/v1/log/bundle", dest)

    def export_sessions(self, ids: list[str], dest: str) -> int:
        """Export one or more sessions as a streamed ZIP via HTTP (REST only)."""
        dl = getattr(self._t, "download_path", None)
        if dl is None:
            raise NotImplementedError("export_sessions needs the REST transport (Client(host=...))")
        return dl("/v1/files/export?ids=" + ",".join(ids), dest)

    # ── namespaces (map to ubus objects; see docs/api/) ──
    @property
    def camera(self) -> Namespace: return Namespace(self._t, "regoggles.camera")

    @property
    def tof(self) -> Namespace: return Namespace(self._t, "regoggles.tof")

    @property
    def auth(self) -> Namespace: return Namespace(self._t, "regoggles.auth")

    @property
    def audio(self) -> Namespace: return Namespace(self._t, "regoggles.audio")

    @property
    def sensor(self) -> Namespace: return Namespace(self._t, "regoggles.sensor")

    @property
    def input(self) -> Namespace: return Namespace(self._t, "regoggles.input")

    @property
    def system(self) -> Namespace: return Namespace(self._t, "regoggles.system")

    @property
    def network(self) -> Namespace: return Namespace(self._t, "regoggles.network.wifi")

    @property
    def ota(self) -> Namespace: return Namespace(self._t, "regoggles.ota")

    @property
    def bt(self) -> Namespace: return Namespace(self._t, "regoggles.bt")

    @property
    def discovery(self) -> Namespace: return Namespace(self._t, "regoggles.discovery")

    @property
    def capture(self) -> Namespace: return Namespace(self._t, "regoggles.capture")

    @property
    def files(self) -> Namespace: return Namespace(self._t, "regoggles.files")

    @property
    def log(self) -> Namespace: return Namespace(self._t, "regoggles.log")

    @property
    def api(self) -> Namespace: return Namespace(self._t, "regoggles.api")

    def events(self, filter: str | list[str] | None = None):
        """Live bus events as {"event", "data"} dicts (see docs/api/events.md);
        the filter is fnmatch patterns, a string or a list."""
        return self._t.events(filter)


class _UbusTransport(Transport):
    """Pure-Python ubus wire client (regoggles.ubus_wire). The same code
    path runs on-device against the real ubusd and on-host against
    tools/mock_ubusd.py — no python3-ubus binding needed.

    call() raises regoggles.ubus_wire.UbusError on nonzero ubus status.
    """

    def __init__(self, socket_path: Optional[str] = None) -> None:
        from regoggles.ubus_wire import UbusConnection, UbusError
        self._UbusError = UbusError
        try:
            self._conn = UbusConnection(socket_path)
        except (FileNotFoundError, ConnectionRefusedError, ConnectionError) as e:
            raise RuntimeError(
                f"no ubusd reachable at {getattr(e, 'filename', '') or 'default socket'}; "
                "on-device run inside the V881 rootfs, or pass "
                "Client(transport=MockTransport()) for host tests, or "
                "Client(host=...) for REST"
            ) from e
        self._objids: dict[str, int] = {}

    def call(self, obj: str, method: str, args: dict | None = None) -> dict:
        objid = self._objids.get(obj)
        if objid is None:
            objid = self._conn.lookup(obj)
            if objid is None:
                raise self._UbusError(4, f"object not found: {obj}")  # NOT_FOUND
            self._objids[obj] = objid
        try:
            return self._conn.invoke(objid, method, args or {})
        except self._UbusError as e:
            # Stale objid: services restart (sysd hot-deploy, crash+respawn)
            # and re-register with a NEW objid; a cached pre-restart id then
            # makes EVERY call to that object fail NOT_FOUND until this
            # process restarts (bench 2026-11-18: btd went half-dead for
            # regoggles.system after a sysd restart). Invalidate and retry
            # once with a fresh lookup.
            if getattr(e, "status", None) != 4 or obj not in self._objids:
                raise
            self._objids.pop(obj, None)
            objid = self._conn.lookup(obj)
            if objid is None:
                raise
            self._objids[obj] = objid
            return self._conn.invoke(objid, method, args or {})

    def discover(self) -> dict:
        raise NotImplementedError(
            "the capability manifest is served by reGogglesd (REST over ubus); "
            "not wired yet — use MockTransport.discover() in host tests"
        )

    def events(self, filter: str | list[str] | None = None) -> Iterator[dict]:
        if filter is None:
            patterns = ["*"]
        elif isinstance(filter, str):
            patterns = [filter]
        else:
            patterns = list(filter)
        for pattern in patterns:
            self._conn.register_events(pattern)
        for name, data in self._conn.events():
            yield {"event": name, "data": data}


class _RestTransport(Transport):
    """reGogglesd REST/WS transport — the off-device twin of _UbusTransport.

    call() → POST /v1/call (Bearer token when one is set), discover() →
    the api.manifest method, events() → WebSocket /v1/events
    (contract: docs/api/index.md).
    Errors re-raise as UbusError with the wire status carried in the body,
    so callers see the same exception either path.
    """

    def __init__(self, host: str, port: int, token: Optional[str] = None,
                 timeout: float = 20.0) -> None:
        self._host = host
        self._port = port
        self.token = token
        self._timeout = timeout

    # ── HTTP plumbing (one request per connection: the v1 contract) ──
    def upload(self, path: str) -> dict:
        """Stream a local file to POST /v1/ota/upload (phase 1 of two-phase
        OTA). Raw sockets, bounded chunks — works against the device's
        python3-light and never buffers the whole image on this side."""
        import hashlib
        import json
        import os
        import socket as _socket

        size = os.path.getsize(path)
        digest = hashlib.sha256()
        s = _socket.socket(_socket.AF_INET, _socket.SOCK_STREAM)
        s.settimeout(120)
        try:
            s.connect((self._host, self._port))
            auth = f"Authorization: Bearer {self.token}\r\n" if self.token else ""
            s.sendall((f"POST /v1/ota/upload HTTP/1.1\r\nHost: {self._host}\r\n"
                       "Content-Type: application/octet-stream\r\n"
                       f"Content-Length: {size}\r\n"
                       f"{auth}"
                       "Connection: close\r\n\r\n").encode())
            with open(path, "rb") as f:
                while True:
                    chunk = f.read(65536)
                    if not chunk:
                        break
                    digest.update(chunk)
                    s.sendall(chunk)
            buf = b""
            while True:
                c = s.recv(65536)
                if not c:
                    break
                buf += c
        finally:
            s.close()
        head, _, body = buf.partition(b"\r\n\r\n")
        status = int(head.split(b"\r\n")[0].split()[1])
        payload = json.loads(body or b"{}")
        if status not in (200, 202):
            from regoggles.ubus_wire import UBUS_STATUS_UNKNOWN_ERROR, UbusError
            raise UbusError(payload.get("status", UBUS_STATUS_UNKNOWN_ERROR),
                            payload.get("message") or payload.get("error", "upload failed"))
        local = digest.hexdigest()
        if payload.get("sha256") and payload["sha256"] != local:
            raise IOError(f"sha256 mismatch after upload: device={payload['sha256']} local={local}")
        return payload

    def download_path(self, path: str, dest: str) -> int:
        """Stream any GET binary route to a local file in 64 KiB chunks."""
        import http.client
        from regoggles.ubus_wire import UBUS_STATUS_UNKNOWN_ERROR, UbusError

        conn = http.client.HTTPConnection(self._host, self._port, timeout=max(60.0, self._timeout))
        try:
            headers = {}
            if self.token:
                headers["Authorization"] = f"Bearer {self.token}"
            conn.request("GET", path, headers=headers)
            resp = conn.getresponse()
            if resp.status != 200:
                raw = resp.read().decode(errors="replace")
                raise UbusError(UBUS_STATUS_UNKNOWN_ERROR, f"HTTP {resp.status}: {raw[:120]}")
            total = 0
            with open(dest, "wb") as f:
                while True:
                    chunk = resp.read(65536)
                    if not chunk:
                        break
                    f.write(chunk)
                    total += len(chunk)
            return total
        finally:
            conn.close()

    def download_file(self, session_id: str, name: str, dest: str) -> int:
        from urllib.parse import quote
        return self.download_path(
            f"/v1/files/download?id={quote(session_id)}&name={quote(name)}", dest)

    def _request(self, method: str, path: str,
                 body: dict | None = None) -> tuple[int, dict | None]:
        import http.client
        import json

        conn = http.client.HTTPConnection(self._host, self._port, timeout=self._timeout)
        try:
            payload = None if body is None else json.dumps(body)
            headers = {"Content-Type": "application/json"}
            if self.token:
                headers["Authorization"] = f"Bearer {self.token}"
            conn.request(method, path, body=payload, headers=headers)
            resp = conn.getresponse()
            data = resp.read()
            return resp.status, (json.loads(data) if data else None)
        finally:
            conn.close()

    def call(self, obj: str, method: str, args: dict | None = None) -> dict:
        from regoggles.ubus_wire import UBUS_STATUS_UNKNOWN_ERROR

        status, body = self._request("POST", "/v1/call",
                                     {"object": obj, "method": method,
                                      "args": args or {}})
        if status == 200 and isinstance(body, dict):
            return body.get("result", {})
        if isinstance(body, dict):  # gateway/service error envelope
            raise RestError(status, body.get("status", UBUS_STATUS_UNKNOWN_ERROR),
                            body.get("message") or body.get("error", "rest error"))
        raise RestError(status, UBUS_STATUS_UNKNOWN_ERROR, f"HTTP {status}")

    def discover(self) -> dict:
        return self.call("regoggles.api", "api.manifest")

    def events(self, filter: str | list[str] | None = None) -> Iterator[dict]:
        import json
        import socket

        from regoggles import ws as ws_codec

        if filter is None:
            patterns = ["*"]
        elif isinstance(filter, str):
            patterns = [filter]
        else:
            patterns = list(filter)
        path = "/v1/events?filter=" + ",".join(patterns)
        if self.token:                     # the WS gate takes the token from the query
            path += "&token=" + self.token
        sock = socket.create_connection((self._host, self._port), timeout=10)
        try:
            ws_codec.client_handshake(sock, self._host, self._port, path)
            sock.settimeout(None)             # event reads block; the server pings when idle
            while True:
                opcode, payload = ws_codec.read_frame(sock)
                if opcode == ws_codec.OP_PING:
                    sock.sendall(ws_codec.encode_frame(ws_codec.OP_PONG,
                                                       payload, mask=True))
                elif opcode == ws_codec.OP_CLOSE:
                    return
                elif opcode == ws_codec.OP_TEXT:
                    yield json.loads(payload)
        finally:
            sock.close()
