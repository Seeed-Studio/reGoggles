"""Server side of the /v1/events WebSocket (RFC 6455 subset).

After the 101, the session is two halves around one socket:
  - reader thread: client frames — ping answered with pong, close echoed
    and the session ends, anything else (unmasked/fragmented/oversized)
    closes with 1002
  - writer loop (this thread): bridge events drained from the subscriber
    queue as JSON text frames; idle ping every IDLE_PING_S so dead peers
    are detected while quiet

Frame shape: `{"event": <name>, "data": {...}}` (the same shape the SDK's
Transport.events() yields), matching docs/api/index.md.
"""
from __future__ import annotations

import json
import queue
import socket
import struct
import threading
import time

from regoggles import ws as ws_codec

from .events import EventBridge
from .httpd import Request

IDLE_PING_S = 30.0
WS_POLL_S = 0.2  # writer wake-up granularity (stop/close latency)


def make_ws_handler(bridge: EventBridge):
    """httpd WsHandler closure: GET /v1/events?filter=pat1,pat2 (fnmatch)."""

    def handler(conn: socket.socket, req: Request, leftover: bytes) -> None:
        response = ws_codec.server_handshake_response(req)
        if response is None:
            conn.sendall(b"HTTP/1.1 400 Bad Request\r\n"
                         b"Content-Type: application/json\r\n"
                         b"Connection: close\r\nContent-Length: 44\r\n\r\n"
                         b'{"error": "E_INVAL", "message": "bad upgrade"}')
            return
        conn.sendall(response)

        raw_filter = req.query.get("filter", "*")
        patterns = [p for p in raw_filter.split(",") if p]
        sub = bridge.subscribe(patterns)
        stop = threading.Event()
        reader = threading.Thread(target=_reader_loop,
                                  args=(conn, stop, leftover), daemon=True)
        reader.start()
        try:
            _writer_loop(conn, sub, stop)
        finally:
            stop.set()
            bridge.unsubscribe(sub)
            try:
                conn.close()
            except OSError:
                pass

    return handler


def _reader_loop(conn: socket.socket, stop: threading.Event,
                 leftover: bytes) -> None:
    buf = leftover  # frames a client pipelined right after the handshake
    try:
        conn.settimeout(0.5)
        while not stop.is_set():
            decoded = ws_codec.decode_frame(buf)
            if decoded is None:  # no (complete) frame yet: pull more bytes
                try:
                    chunk = conn.recv(65536)
                except socket.timeout:
                    continue
                except OSError:
                    return
                if not chunk:
                    return  # EOF
                buf += chunk
                continue
            _fin, opcode, masked, payload, consumed = decoded
            buf = buf[consumed:]
            if not masked:  # client→server frames MUST be masked (RFC 6455)
                _close(conn, 1002)
                return
            if not _client_frame(conn, opcode, payload):
                return
    except (ConnectionError, ValueError, OSError):
        return
    finally:
        stop.set()


def _client_frame(conn: socket.socket, opcode: int, payload: bytes) -> bool:
    """Act on one client frame; False ends the session."""
    if opcode == ws_codec.OP_PING:
        conn.sendall(ws_codec.encode_frame(ws_codec.OP_PONG, payload))
    elif opcode == ws_codec.OP_CLOSE:
        try:
            conn.sendall(ws_codec.encode_frame(ws_codec.OP_CLOSE, payload))
        except OSError:
            pass
        return False
    elif opcode not in (ws_codec.OP_TEXT, ws_codec.OP_PONG):
        # control-plane bridge: clients listen; stray frames end it
        _close(conn, 1002)
        return False
    return True


def _writer_loop(conn: socket.socket, sub, stop: threading.Event) -> None:
    last_send = time.monotonic()
    while not stop.is_set() and not sub.closed.is_set():
        try:
            name, data = sub.queue.get(timeout=WS_POLL_S)
        except queue.Empty:
            if time.monotonic() - last_send >= IDLE_PING_S:
                conn.sendall(ws_codec.encode_frame(ws_codec.OP_PING, b""))
                last_send = time.monotonic()
            continue
        if name is None:  # bridge closed us (bus lost): clean close, exit
            _close(conn, 1001)
            return
        try:
            if sub.dropped:
                overflow = {"event": "ws.overflow", "data": {"dropped": sub.dropped}}
                conn.sendall(ws_codec.encode_frame(
                    ws_codec.OP_TEXT, json.dumps(overflow).encode()))
                sub.dropped = 0
            frame = json.dumps({"event": name, "data": data}).encode()
            conn.sendall(ws_codec.encode_frame(ws_codec.OP_TEXT, frame))
            last_send = time.monotonic()
        except OSError:
            return  # peer gone; reader thread notices next poll


def _close(conn: socket.socket, code: int) -> None:
    try:
        conn.sendall(ws_codec.encode_frame(ws_codec.OP_CLOSE,
                                           struct.pack(">H", code)))
    except OSError:
        pass
