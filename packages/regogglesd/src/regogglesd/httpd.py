"""Minimal HTTP/1.1 server: raw sockets, one thread per connection.

Deliberately stdlib-only without http.server — on the 62 MB V881 the daemon's
job is a JSON control plane for 1–3 clients, and http.server would drag
python3-urllib/email into the image for nothing we use (same philosophy as
the pure-Python ubus wire client).

v1 contract, pinned in docs/api/index.md:
  - one request per connection (`Connection: close` on every response)
  - Content-Length bodies only — Transfer-Encoding gets 400
  - no pipelining; anything after the first request on a socket is ignored
"""
from __future__ import annotations

import json
import socket
import os
import threading
import time
from typing import Any, Callable, Iterator, Optional

MAX_LINE = 8192        # request line
MAX_HEADER_BYTES = 1 << 16
MAX_HEADERS = 64
MAX_BODY = 1 << 20     # 1 MiB; control-plane payloads are tiny
CONN_TIMEOUT = 30.0    # per-recv: a stalled client cannot pin a thread forever
# thread/RAM ceiling; excess -> 503. 12 = two browser tabs' worth of
# long-lived sockets (events + agent-chat WS each) plus REST transients —
# each pinned WS holds one thread for its lifetime. Override per boot
# with REGOGGLESD_MAX_CONNECTIONS (board RAM verified: python thread
# stacks are ~100 kB, zeroclaw sits at ~43 MB RSS, MemAvailable ~60 MB).
SLOT_WAIT_S = 4.0          # how long a burst waits for a free slot
MAX_CONNECTIONS = 24      # a console polls with 2-4 at a time; two clients must fit

# JSON route: handler(request) -> (http_status, payload_dict_or_list)
JsonHandler = Callable[["Request"], tuple[int, Any]]
# WS route: handler(conn, request, leftover) — writes the 101 itself, then
# owns conn; `leftover` holds any bytes already read past the request head
WsHandler = Callable[[socket.socket, "Request", bytes], None]
# Streaming route: handler consumes body chunks as they arrive (bulk data —
# e.g. an OTA image — must never be buffered whole on a 62 MB device)
StreamHandler = Callable[["Request", Iterator[bytes]], tuple[int, Any]]
# Auth gate: raises (AuthError-compatible with .status/.message) to reject;
# runs BEFORE routing (login page and the SPA shell stay public)
AuthGate = Callable[["Request"], None]
# Bytes/s one bulk reply (a download, an export) may run at; 0 = uncapped
RateFor = Callable[["Request"], int]


class Request:
    __slots__ = ("method", "path", "query", "headers", "body", "local_ip",
                 "local_port", "peer_ip")

    def __init__(self, method: str, path: str, query: dict[str, str],
                 headers: dict[str, str], body: bytes,
                 local_ip: str = "", local_port: int = 0,
                 peer_ip: str = "") -> None:
        self.method = method
        self.path = path
        self.query = query   # query-string params, last occurrence wins
        self.headers = headers  # lower-cased names
        self.body = body
        self.local_ip = local_ip   # the device address this client reached
        self.local_port = local_port
        self.peer_ip = peer_ip     # the client's address ("" when unknown)


class _HttpError(Exception):
    """Protocol-level failure -> an immediate JSON error response."""

    def __init__(self, status: int, message: str, error: str = "E_INVAL") -> None:
        self.status = status
        self.message = message
        self.error = error
        super().__init__(message)


class _BodyChunks:
    """Streaming path: yield body chunks as they arrive (never buffered
    whole). Each recv is bounded by the connection timeout, so a flowing
    transfer stays alive while a stalled one is dropped. `remaining` is
    what the handler left unread."""

    def __init__(self, conn: socket.socket, length: int, leftover: bytes) -> None:
        self.conn = conn
        self.remaining = length
        self.leftover = leftover

    def __iter__(self):
        if self.leftover and self.remaining > 0:
            first = self.leftover[:self.remaining]
            self.remaining -= len(first)
            yield first
        while self.remaining > 0:
            chunk = self.conn.recv(min(65536, self.remaining))
            if not chunk:
                raise ConnectionError("client closed mid-body")
            self.remaining -= len(chunk)
            yield chunk


class HttpServer:
    """Accept loop in the calling thread; one daemon thread per connection.

    Bounded by design: per-recv `timeout_s` (a stalled or trickling client
    is dropped, it cannot pin a thread) and `max_connections` (thread/RAM
    ceiling on a 62 MB device: a burst waits SLOT_WAIT_S for a slot, a
    sustained overload gets a 503 E_BUSY). A slow
    BULK transfer belongs on a streaming route (handler receives chunks),
    never in a buffered /v1/call body."""

    def __init__(self, host: str, port: int,
                 routes: dict[tuple[str, str], JsonHandler],
                 ws_routes: Optional[dict[str, WsHandler]] = None,
                 stream_routes: Optional[dict[tuple[str, str], StreamHandler]] = None,
                 raw_routes: Optional[dict[tuple[str, str], Any]] = None,
                 # (method,path) -> handler(req) -> (status, ctype, path,
                 # download_name): streamed from disk with HTTP Range/206
                 file_routes: Optional[dict[tuple[str, str], Any]] = None,
                 # (method,path) -> handler(req) -> (status, ctype,
                 # download_name, chunk_iter): chunked streaming (zips)
                 chunk_routes: Optional[dict[tuple[str, str], Any]] = None,
                 # GET-only static files: (mount, directory, index). The mount
                 # itself serves the index file, "<mount>/<name>" a file below
                 # the directory; read from disk per request
                 static_dirs: Optional[list[tuple[str, str, Optional[str]]]] = None,
                 auth_gate: Optional[AuthGate] = None,
                 timeout_s: float = CONN_TIMEOUT,
                 max_connections: int = MAX_CONNECTIONS,
                 rate_for: Optional[RateFor] = None) -> None:
        self.host = host
        self.port = port
        self.routes = routes
        self.ws_routes = ws_routes or {}
        self.stream_routes = stream_routes or {}
        # (method,path) -> handler(req) -> (status, content_type, bytes,
        # extra_headers): small binary responses
        self.raw_routes = raw_routes or {}
        # large files: streamed, never buffered (recordings)
        self.file_routes = file_routes or {}
        # generated streams (session zip): chunked transfer, unknown length
        self.chunk_routes = chunk_routes or {}
        # the consoles on disk (one directory per package)
        self.static_dirs = static_dirs or []
        # runs after head parse, before routing; raises to reject. The SPA
        # shell and the login endpoint stay public (gate decides).
        self.auth_gate = auth_gate
        self.timeout_s = timeout_s
        self.max_connections = max_connections
        # the thermal policy's download pace, when it asks for one
        self.rate_for = rate_for
        self._pace_cond = threading.Condition()
        self._pace_at = 0.0
        self._pace_credit = 0.0
        self._srv: Optional[socket.socket] = None
        self._shutdown = threading.Event()
        self._active = 0
        # a burst beyond the cap waits here for a free slot (a page fires a
        # dozen requests at once); only a sustained overload gets the 503
        self._slot = threading.Condition()
        try:
            # musl gives new threads ~128 KiB: too little for recursion in
            # a parser, and a blown stack is a SIGSEGV, not an exception
            threading.stack_size(1024 * 1024)
        except (ValueError, RuntimeError):
            pass

    # ── lifecycle ───────────────────────────────────────────────────
    def bind(self) -> None:
        self._srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._srv.bind((self.host, self.port))
        self._srv.listen(64)
        self.port = self._srv.getsockname()[1]  # resolve port 0

    def serve_forever(self) -> None:
        assert self._srv is not None, "bind() first"
        self._srv.settimeout(0.5)
        while not self._shutdown.is_set():
            try:
                conn, _addr = self._srv.accept()
            except socket.timeout:
                continue
            except OSError:
                if self._shutdown.is_set():
                    break
                raise
            if not self._take_slot():
                # bounded by design: reject with E_BUSY, free the slot
                try:
                    self._send_json(conn, 503,
                                    {"error": "E_BUSY",
                                     "message": "too many connections"})
                except OSError:
                    pass
                self._reject_close(conn)
                continue
            t = threading.Thread(target=self._serve_conn, args=(conn,), daemon=True)
            t.start()

    def _take_slot(self) -> bool:
        """Wait up to SLOT_WAIT_S for a serving slot; False = still full."""
        with self._slot:
            if not self._slot.wait_for(
                    lambda: self._active < self.max_connections,
                    timeout=SLOT_WAIT_S):
                return False
            self._active += 1
            return True

    def shutdown(self) -> None:
        self._shutdown.set()

    # ── per-connection ──────────────────────────────────────────────
    def _serve_conn(self, conn: socket.socket) -> None:
        try:
            conn.settimeout(self.timeout_s)  # per-recv, not cumulative
            req, length, leftover = self._read_head(conn)
            if req.method == "OPTIONS":
                # CORS preflight: browsers send it WITHOUT auth headers —
                # must pass before the gate
                conn.sendall((f"HTTP/1.1 204 {self._reason(204)}\r\n"
                              f"Content-Length: 0\r\n"
                              + HttpServer.CORS +
                              "Connection: close\r\n\r\n").encode())
                return
            static = self._static_file(req)
            if static is not None:
                self._send_static(conn, req, *static)
                return
            if self.auth_gate is not None:
                try:
                    self.auth_gate(req)
                except Exception as e:  # AuthError-alike: .status/.message
                    self._try_send_json(conn, getattr(e, "status", 401),
                                        {"error": "E_PERM",
                                         "message": getattr(e, "message", str(e))})
                    self._reject_close(conn)
                    return
            if req.path in self.ws_routes:
                if not self._is_ws_upgrade(req):
                    raise _HttpError(400, "expected websocket upgrade headers")
                # the WS handler takes the socket over (writes the 101 itself);
                # `leftover` may already hold client frames after the handshake
                self.ws_routes[req.path](conn, req, leftover)
                return  # connection ownership transferred
            stream = self.stream_routes.get((req.method, req.path))
            if stream is not None:
                body = self._body_chunks(conn, length, leftover)
                status, payload = stream(req, body)
                self._send_json(conn, status, payload)
                if body.remaining > 0:
                    # rejected before the body arrived (bad name, 413): drain
                    # or the close sends RST and the client loses the reply
                    self._reject_close(conn)
                return
            req_full = self._finish_body(conn, req, length, leftover)
            chunker = self.chunk_routes.get((req_full.method, req_full.path))
            if chunker is not None:
                status, ctype, dlname, chunks = chunker(req_full)
                if status != 200 or chunks is None:
                    # a dict is the full error envelope, a string the message
                    body = dlname if isinstance(dlname, dict) else {
                        "error": "E_NOENT", "message": dlname or "not found"}
                    self._send_raw(conn, status, "application/json",
                                   json.dumps(body).encode())
                    return
                head = (f"HTTP/1.1 200 {self._reason(200)}\r\n"
                        f"Content-Type: {ctype}\r\n"
                        f"Transfer-Encoding: chunked\r\n"
                        f'Content-Disposition: attachment; filename="{dlname}"\r\n'
                        "Cache-Control: no-cache\r\n" + HttpServer.CORS +
                        "Connection: close\r\n\r\n")
                conn.sendall(head.encode())
                cap = self._rate(req_full)
                try:
                    for c in (self._throttled(chunks, cap) if cap else chunks):
                        if c:
                            conn.sendall(f"{len(c):x}\r\n".encode() + c + b"\r\n")
                    conn.sendall(b"0\r\n\r\n")
                except OSError:
                    pass  # client went away
                return
            filer = self.file_routes.get((req_full.method, req_full.path))
            if filer is None and req_full.method == "HEAD":
                filer = self.file_routes.get(("GET", req_full.path))
            if filer is not None:
                status, ctype, path, dlname = filer(req_full)
                cap = self._rate(req_full)
                self._send_file(conn, status, ctype, path, dlname,
                                req_full.headers.get("range"),
                                head_only=(req_full.method == "HEAD"),
                                pace=(lambda n: self._pace(n, cap)) if cap else None)
                return
            raw = self.raw_routes.get((req_full.method, req_full.path))
            if raw is not None:
                status, ctype, body, extra = raw(req_full)
                self._send_raw(conn, status, ctype, body, extra)
                return
            handler = self._route(req_full)
            status, payload = handler(req_full)
            self._send_json(conn, status, payload)
        except _HttpError as e:
            self._try_send_json(conn, e.status, {"error": e.error, "message": e.message})
            self._reject_close(conn)  # body may be unread: drain or we RST
            return
        except socket.timeout:
            pass  # stalled client: drop silently, it is not reading anyway
        except (ConnectionError, BrokenPipeError):
            pass  # a client that closed before/while we answered: nothing to log
        except Exception as e:  # never let one connection kill the daemon
            print(f"httpd: internal error: {e!r}", flush=True)
            self._try_send_json(conn, 500, {"error": "E_INTERNAL", "message": str(e)})
            self._reject_close(conn)
            return
        finally:
            with self._slot:
                self._active -= 1
                self._slot.notify()
            try:
                conn.close()
            except OSError:
                pass

    @staticmethod
    def _reject_close(conn: socket.socket) -> None:
        """Close after an error/rejection. The request body may still be
        arriving; closing with unread receive data sends RST and the client
        loses the error response it was entitled to — drain briefly first.
        Normal (fully-read) connections close directly and skip this cost."""
        try:
            conn.settimeout(0.3)
            while conn.recv(4096):
                pass
        except OSError:
            pass
        try:
            conn.close()
        except OSError:
            pass

    # ── download pace ───────────────────────────────────────────────
    def _rate(self, req: Request) -> int:
        if self.rate_for is None:
            return 0
        try:
            return max(0, int(self.rate_for(req)))
        except Exception:
            return 0                # a pace is an option, never a failed download

    def _pace(self, nbytes: int, cap: int) -> None:
        """One token bucket for every paced transfer (the policy names a
        device-wide pace, not one per connection): cap bytes/s with a
        one-second burst, so small files never wait."""
        with self._pace_cond:
            now = time.monotonic()
            self._pace_credit = min(self._pace_credit + (now - self._pace_at) * cap, cap)
            self._pace_at = now
            if self._pace_credit >= nbytes:
                self._pace_credit -= nbytes
                return
            wait = (nbytes - self._pace_credit) / cap
            self._pace_credit = 0.0
            self._pace_at = now + wait      # the tokens waited for are spent, not accrued
        time.sleep(wait)

    def _throttled(self, chunks: Iterator[bytes], cap: int):
        for c in chunks:
            yield c
            if c:
                self._pace(len(c), cap)

    def _route(self, req: Request) -> JsonHandler:
        handler = self.routes.get((req.method, req.path))
        if handler is not None:
            return handler
        if (req.method, req.path) in self.stream_routes:
            raise _HttpError(405, f"method not allowed: {req.method}")
        if any(path == req.path for (_m, path) in self.routes) or \
                any(path == req.path for (_m, path) in self.stream_routes):
            raise _HttpError(405, f"method not allowed: {req.method}")
        raise _HttpError(404, f"no such route: {req.path}", error="E_NOENT")

    def _finish_body(self, conn: socket.socket, req: Request, length: int,
                     leftover: bytes) -> Request:
        """Complete a buffered Request from the head (MAX_BODY bounded)."""
        if length > MAX_BODY:
            raise _HttpError(413, f"body too large for /v1/call (max {MAX_BODY}; "
                                  "bulk data belongs on a streaming route)")
        body = bytearray(leftover)
        while len(body) < length:
            chunk = conn.recv(min(65536, length - len(body)))
            if not chunk:
                raise ConnectionError("client closed mid-body")
            body += chunk
        return Request(req.method, req.path, req.query, req.headers,
                       bytes(body[:length]), req.local_ip, req.local_port,
                       req.peer_ip)

    # ── parsing ─────────────────────────────────────────────────────
    def _read_head(self, conn: socket.socket) -> tuple[Request, int, bytes]:
        """Request head + declared Content-Length + leftover body bytes."""
        try:
            local_ip, local_port = conn.getsockname()[:2]
        except OSError:
            local_ip, local_port = "", 0
        try:
            peer_ip = conn.getpeername()[0]
        except OSError:
            peer_ip = ""
        head = b""
        while b"\r\n\r\n" not in head:
            if len(head) > MAX_HEADER_BYTES:
                raise _HttpError(431, "header block too large")
            chunk = conn.recv(4096)
            if not chunk:
                raise ConnectionError("client closed before sending a request")
            head += chunk
        head, leftover = head.split(b"\r\n\r\n", 1)

        lines = head.split(b"\r\n")
        request_line = lines[0].decode("latin-1")
        parts = request_line.split()
        if len(parts) != 3 or not parts[2].startswith("HTTP/1."):
            raise _HttpError(400, f"malformed request line: {request_line!r}")
        method, target = parts[0].upper(), parts[1]
        if len(target) > MAX_LINE:
            raise _HttpError(414, "request target too long")

        headers: dict[str, str] = {}
        for raw in lines[1:]:
            if len(headers) >= MAX_HEADERS:
                raise _HttpError(431, "too many headers")
            if not raw:
                continue
            name, sep, value = raw.decode("latin-1").partition(":")
            if not sep:
                raise _HttpError(400, f"malformed header: {raw!r}")
            headers[name.strip().lower()] = value.strip()

        if "transfer-encoding" in headers:
            raise _HttpError(400, "transfer-encoding not supported; use content-length")

        path, _, query_string = target.partition("?")
        query: dict[str, str] = {}
        for pair in query_string.split("&"):
            if not pair:
                continue
            key, _, val = pair.partition("=")
            query[_unquote(key)] = _unquote(val)

        length = int(headers.get("content-length", "0") or "0")
        if length < 0:
            raise _HttpError(400, "negative content-length")
        return Request(method, path, query, headers, b"", local_ip,
                       local_port, peer_ip), length, leftover

    def _body_chunks(self, conn: socket.socket, length: int, leftover: bytes) -> "_BodyChunks":
        return _BodyChunks(conn, length, leftover)

    @staticmethod
    def _is_ws_upgrade(req: Request) -> bool:
        return (req.headers.get("upgrade", "").lower() == "websocket"
                and "sec-websocket-key" in req.headers)

    # ── responses ───────────────────────────────────────────────────
    # CORS on every API response: the console can be hosted anywhere
    # (localhost, jump host) and pointed at this device by address.
    # Auth still gates everything — a foreign page holds no token.
    CORS = ("Access-Control-Allow-Origin: *\r\n"
            "Access-Control-Allow-Methods: GET, HEAD, POST, OPTIONS\r\n"
            "Access-Control-Allow-Headers: Content-Type, Authorization\r\n")

    # status line reason phrases (RFC 9110): no http.client in the image
    REASON = {101: "Switching Protocols", 200: "OK", 204: "No Content",
              206: "Partial Content", 400: "Bad Request", 401: "Unauthorized",
              403: "Forbidden", 404: "Not Found", 405: "Method Not Allowed",
              409: "Conflict", 413: "Content Too Large", 414: "URI Too Long",
              416: "Range Not Satisfiable", 431: "Request Header Fields Too Large",
              500: "Internal Server Error", 501: "Not Implemented",
              502: "Bad Gateway", 503: "Service Unavailable",
              504: "Gateway Timeout"}
    _NOT_FOUND = b'{"error":"E_NOENT","message":"no such file"}'

    @classmethod
    def _reason(cls, status: int) -> str:
        return cls.REASON.get(status, "")

    @classmethod
    def _send_file(cls, conn: socket.socket, status: int, content_type: str,
                   path: str, dlname: str = "", range_hdr: Optional[str] = None,
                   head_only: bool = False,
                   pace: Optional[Callable[[int], None]] = None) -> None:
        """Stream a file from disk in 256 KiB chunks (64 KiB under a pace;
        zero buffering — recordings are tens of MB on a 62 MB device).
        Single-range `Range: bytes=a-b` → 206 + Content-Range so browsers
        and `curl -C -` can resume; unsatisfiable → 416. HEAD supported."""
        if status != 200:
            cls._send_raw(conn, status, "application/json", cls._NOT_FOUND)
            return
        try:
            size = os.path.getsize(path)
        except OSError:
            cls._send_raw(conn, 404, "application/json", cls._NOT_FOUND)
            return
        start, end = 0, size - 1
        partial = False
        if range_hdr and range_hdr.startswith("bytes=") and "," not in range_hdr:
            a, _, b = range_hdr[6:].partition("-")
            try:
                if a:
                    start = int(a)
                    end = int(b) if b else size - 1
                elif b:                    # suffix: last N bytes
                    start = max(0, size - int(b))
                if start >= size or start > end:
                    conn.sendall((f"HTTP/1.1 416 {cls._reason(416)}\r\n"
                                  f"Content-Range: bytes */{size}\r\n"
                                  f"Content-Length: 0\r\n" + HttpServer.CORS +
                                  "Connection: close\r\n\r\n").encode())
                    return
                end = min(end, size - 1)
                partial = True
            except ValueError:
                start, end, partial = 0, size - 1, False
        length = end - start + 1
        status = 206 if partial else 200
        head = (f"HTTP/1.1 {status} {cls._reason(status)}\r\n"
                f"Content-Type: {content_type}\r\n"
                f"Content-Length: {length}\r\n"
                f"Accept-Ranges: bytes\r\n")
        if partial:
            head += f"Content-Range: bytes {start}-{end}/{size}\r\n"
        if dlname:
            head += f'Content-Disposition: attachment; filename="{dlname}"\r\n'
        head += ("Cache-Control: no-cache\r\n" + HttpServer.CORS +
                 "Connection: close\r\n\r\n")
        conn.sendall(head.encode())
        if head_only or length == 0:
            return
        try:
            with open(path, "rb") as f:
                f.seek(start)
                remaining = length
                while remaining > 0:
                    chunk = f.read(min(64 * 1024 if pace else 256 * 1024, remaining))
                    if not chunk:
                        break
                    conn.sendall(chunk)
                    remaining -= len(chunk)
                    if pace:
                        pace(len(chunk))
        except OSError:
            pass  # client went away mid-transfer

    @staticmethod
    def _send_raw(conn: socket.socket, status: int, content_type: str,
                  body: bytes,
                  extra_headers: Optional[list[str]] = None,
                  cache: str = "no-cache") -> None:
        """Non-JSON response (static assets, binary downloads)."""
        head = (f"HTTP/1.1 {status} {HttpServer._reason(status)}\r\n"
                f"Content-Type: {content_type}\r\n"
                f"Content-Length: {len(body)}\r\n"
                + "".join(h + "\r\n" for h in (extra_headers or [])) +
                f"Cache-Control: {cache}\r\n"
                + HttpServer.CORS +
                "Connection: close\r\n\r\n")
        conn.sendall(head.encode() + body)

    # ── the consoles: files below their directories ─────────────────
    _MIME = {".html": "text/html; charset=utf-8",
             ".js": "application/javascript", ".mjs": "application/javascript",
             ".css": "text/css; charset=utf-8", ".svg": "image/svg+xml",
             ".png": "image/png", ".jpg": "image/jpeg", ".jpeg": "image/jpeg",
             ".gif": "image/gif", ".webp": "image/webp", ".ico": "image/x-icon",
             ".json": "application/json", ".map": "application/json",
             ".txt": "text/plain; charset=utf-8", ".wasm": "application/wasm",
             ".woff": "font/woff", ".woff2": "font/woff2", ".ttf": "font/ttf"}

    def _static_file(self, req: Request) -> Optional[tuple[str, int, int, str, bool]]:
        """(path, mtime, size, content type, cacheable) of the file this GET
        stands for; None when the path is not one of the mounted files."""
        p = req.path
        if req.method != "GET" or "\x00" in p:
            return None
        for mount, root, index in self.static_dirs:
            base = mount.rstrip("/")
            if p in (mount, base, base + "/"):
                if index is None:
                    continue
                rel = index
            elif p.startswith(base + "/"):
                rel = p[len(base) + 1:]
            else:
                continue
            if not rel or rel.startswith(".") or "/." in rel \
                    or ".." in rel.split("/"):
                continue
            path = os.path.join(root, *rel.split("/"))
            if not os.path.isfile(path):
                continue   # a later mount may hold this path
            st = os.stat(path)
            return (path, int(st.st_mtime), st.st_size,
                    self._MIME.get(os.path.splitext(path)[1].lower(),
                                   "application/octet-stream"),
                    "/assets/" in p)   # content-hashed names: cache for good
        return None

    def _send_static(self, conn: socket.socket, req: Request, path: str,
                     mtime: int, size: int, ctype: str, cacheable: bool) -> None:
        etag = f'"{mtime:x}-{size:x}"'
        cache = "public, max-age=31536000, immutable" if cacheable else "no-cache"
        if req.headers.get("if-none-match") == etag:
            conn.sendall((f"HTTP/1.1 304 {self._reason(304)}\r\n"
                          f"ETag: {etag}\r\nCache-Control: {cache}\r\n"
                          "Content-Length: 0\r\n" + HttpServer.CORS +
                          "Connection: close\r\n\r\n").encode())
            return
        try:
            with open(path, "rb") as f:
                body = f.read()
        except OSError:
            self._try_send_json(conn, 404, {"error": "E_NOENT", "message": "not found"})
            return
        self._send_raw(conn, 200, ctype, body, [f"ETag: {etag}"], cache)

    @staticmethod
    def _send_json(conn: socket.socket, status: int, payload: Any,
                   extra_headers: Optional[list[str]] = None) -> None:
        body = json.dumps(payload).encode()
        head = (f"HTTP/1.1 {status} {HttpServer._reason(status)}\r\n"
                "Content-Type: application/json\r\n"
                f"Content-Length: {len(body)}\r\n"
                + "".join(h + "\r\n" for h in (extra_headers or []))
                + HttpServer.CORS
                + "Connection: close\r\n\r\n")
        conn.sendall(head.encode() + body)

    def _try_send_json(self, conn: socket.socket, status: int, payload: Any) -> None:
        try:
            self._send_json(conn, status, payload)
        except OSError:
            pass


def _unquote(s: str) -> str:
    """%-decoding for query values (+ means space), good enough for filters."""
    if "+" in s:
        s = s.replace("+", " ")
    if "%" not in s:
        return s
    out = bytearray()
    i = 0
    while i < len(s):
        if s[i] == "%" and i + 3 <= len(s):
            try:
                out.append(int(s[i + 1:i + 3], 16))
                i += 3
                continue
            except ValueError:
                pass
        out.extend(s[i].encode())
        i += 1
    return out.decode("utf-8", "replace")
