"""RFC 6455 WebSocket subset: frame codec + handshake helpers.

Shared by the regogglesd server bridge and the SDK's _RestTransport client,
so both ends exercise one implementation of the wire format. Scope is the
control-plane need: text/ping/pong/close frames, 7/16/64-bit lengths, no
compression (no RSV bits), no fragmentation (FIN must be 1), no continuation.

Masking rules are enforced by the callers: client→server frames MUST be
masked (the server rejects bare frames with close 1002), server→client
frames MUST NOT be.
"""
from __future__ import annotations

import base64
import hashlib
import os
import socket
import struct
from typing import Optional

OP_CONT = 0x0
OP_TEXT = 0x1
OP_BINARY = 0x2
OP_CLOSE = 0x8
OP_PING = 0x9
OP_PONG = 0xA

WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
MAX_FRAME = 1 << 20  # control-plane frames are small; larger is a protocol error


def accept_key(client_key: str) -> str:
    """Sec-WebSocket-Accept = base64(sha1(key + GUID))."""
    return base64.b64encode(hashlib.sha1((client_key + WS_GUID).encode()).digest()).decode()


def encode_frame(opcode: int, payload: bytes, mask: bool = False) -> bytes:
    """One FIN frame. `mask=True` generates a random masking key (client role)."""
    header = bytearray([0x80 | opcode])
    length = len(payload)
    if mask:
        key = os.urandom(4)
    if length < 126:
        header.append(length | (0x80 if mask else 0))
    elif length < (1 << 16):
        header.append(126 | (0x80 if mask else 0))
        header += struct.pack(">H", length)
    else:
        header.append(127 | (0x80 if mask else 0))
        header += struct.pack(">Q", length)
    if not mask:
        return bytes(header) + payload
    return bytes(header) + key + _xor_mask(payload, key)


def _xor_mask(payload: bytes, key: bytes) -> bytes:
    return bytes(b ^ key[i & 3] for i, b in enumerate(payload))


def decode_frame(buf: bytes) -> Optional[tuple[bool, int, bool, bytes, int]]:
    """Decode one frame from `buf`.

    Returns (fin, opcode, masked, payload, consumed) or None when the buffer
    holds less than one complete frame. Raises ValueError on oversized or
    truncated-header frames the caller should treat as a protocol error.
    """
    if len(buf) < 2:
        return None
    fin = bool(buf[0] & 0x80)
    if buf[0] & 0x70:  # RSV bits set: compression/extensions we did not agree to
        raise ValueError("RSV bits set")
    opcode = buf[0] & 0x0F
    masked = bool(buf[1] & 0x80)
    length = buf[1] & 0x7F
    off = 2
    if length == 126:
        if len(buf) < off + 2:
            return None
        (length,) = struct.unpack_from(">H", buf, off)
        off += 2
    elif length == 127:
        if len(buf) < off + 8:
            return None
        (length,) = struct.unpack_from(">Q", buf, off)
        off += 8
    if length > MAX_FRAME:
        raise ValueError(f"frame too large: {length}")
    mask_key = b""
    if masked:
        if len(buf) < off + 4:
            return None
        mask_key = buf[off:off + 4]
        off += 4
    if len(buf) < off + length:
        return None
    payload = buf[off:off + length]
    if masked:
        payload = _xor_mask(payload, mask_key)
    return fin, opcode, masked, payload, off + length


def read_frame(sock: socket.socket) -> tuple[int, bytes]:
    """Blocking read of one complete frame; returns (opcode, payload).

    Raises ConnectionError on close/EOF and ValueError on protocol errors
    (caller closes with 1002). Fragmented frames are rejected.
    """
    buf = b""
    while True:
        decoded = decode_frame(buf)
        if decoded is not None:
            break
        chunk = sock.recv(65536)
        if not chunk:
            raise ConnectionError("socket closed mid-frame")
        buf += chunk
    fin, opcode, _masked, payload, _consumed = decoded
    if not fin:
        raise ValueError("fragmented frame")
    return opcode, payload


# ── handshakes ─────────────────────────────────────────────────────────
def server_handshake_response(req) -> Optional[bytes]:
    """101 response bytes for a Request with upgrade headers, or None (with
    the caller sending a 400) when required headers are missing."""
    key = req.headers.get("sec-websocket-key")
    version = req.headers.get("sec-websocket-version", "")
    if not key or version != "13":
        return None
    return ("HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            f"Sec-WebSocket-Accept: {accept_key(key)}\r\n\r\n").encode()


def client_handshake(sock: socket.socket, host: str, port: int, path: str) -> bytes:
    """Send the upgrade request and validate the 101 (incl. accept key).

    Returns any bytes the server sent after the 101 header (proxies must
    not lose a frame that arrived pipelined with the handshake).
    """
    key = base64.b64encode(os.urandom(16)).decode()
    request = (f"GET {path} HTTP/1.1\r\n"
               f"Host: {host}:{port}\r\n"
               "Upgrade: websocket\r\n"
               "Connection: Upgrade\r\n"
               f"Sec-WebSocket-Key: {key}\r\n"
               "Sec-WebSocket-Version: 13\r\n\r\n")
    sock.sendall(request.encode())
    response = b""
    while b"\r\n\r\n" not in response:
        chunk = sock.recv(4096)
        if not chunk:
            raise ConnectionError("closed during handshake")
        response += chunk
    head, _, leftover = response.partition(b"\r\n\r\n")
    status_line = head.split(b"\r\n")[0].decode("latin-1")
    if " 101 " not in f"{status_line} ":
        raise ConnectionError(f"upgrade refused: {status_line}")
    headers = {}
    for line in head.splitlines()[1:]:
        name, _, value = line.partition(b":")
        headers[name.decode("latin-1").strip().lower()] = \
            value.strip().decode("latin-1")
    if headers.get("sec-websocket-accept") != accept_key(key):
        raise ConnectionError("sec-websocket-accept mismatch")
    return leftover
