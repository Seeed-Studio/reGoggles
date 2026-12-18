"""Pure-Python ubus wire protocol: blobmsg codec + client connection.

Byte-exact against the SDK's libubox/libubus headers (ubusmsg.h, libubus.h of
ubus-2021-06-30, blob.h/blobmsg.h of libubox-2021-05-16), so the same code
talks to the real ubusd on-device and to tools/mock_ubusd.py on the host.

Wire layout (verified from the headers, not from memory):

  message   = ubus_msghdr (8 bytes) + blob stream
  msghdr    = u8 version (always 0) | u8 type | u16 seq | u32 peer
              -- packed struct, HOST byte order (libubus assigns the fields
              directly; both ends are little-endian here)
  blob attr = u32 big-endian (id << 24 | payload_len) + payload, padded to 4
              named blobmsg attrs also set bit 31 (BLOB_ATTR_EXTENDED)
  blobmsg   = blob attr whose id is a blobmsg_type; payload =
              u16 BE namelen + name bytes incl NUL, padded to 8, + value
  values    = big-endian throughout (INT8/16/32/64, DOUBLE = IEEE bits as
              BE u64, STRING = NUL-terminated)

Control-plane messages carry plain blob attrs at the top level (OBJID,
METHOD, DATA); method arguments and replies inside UBUS_ATTR_DATA use
blobmsg (named table fields, as produced by blobmsg_add_*).
"""
from __future__ import annotations

import collections
import os
import socket
import struct
from typing import Any, Iterator, Optional, Union

# ── constants (ubusmsg.h) ──────────────────────────────────────────────
# Tina's libubus is built with its socket at /var/run/ubus/ubus.sock (not
# upstream's /var/run/ubus.sock); the C services link that default. The
# pure-Python client matches the board — board-verified 2026-08-24 (the
# daemon connected to the old path got E_UNAVAILABLE on every /v1/call).
UBUS_UNIX_SOCKET = "/var/run/ubus/ubus.sock"

UBUS_MSG_HELLO = 0
UBUS_MSG_STATUS = 1
UBUS_MSG_DATA = 2
UBUS_MSG_PING = 3
UBUS_MSG_LOOKUP = 4
UBUS_MSG_INVOKE = 5
UBUS_MSG_ADD_OBJECT = 6
UBUS_MSG_REMOVE_OBJECT = 7
UBUS_MSG_MONITOR = 11

UBUS_ATTR_UNSPEC = 0
UBUS_ATTR_STATUS = 1
UBUS_ATTR_OBJPATH = 2
UBUS_ATTR_OBJID = 3
UBUS_ATTR_METHOD = 4
UBUS_ATTR_OBJTYPE = 5
UBUS_ATTR_SIGNATURE = 6
UBUS_ATTR_DATA = 7

UBUS_STATUS_OK = 0
UBUS_STATUS_INVALID_COMMAND = 1
UBUS_STATUS_INVALID_ARGUMENT = 2
UBUS_STATUS_METHOD_NOT_FOUND = 3
UBUS_STATUS_NOT_FOUND = 4
UBUS_STATUS_NO_DATA = 5
UBUS_STATUS_PERMISSION_DENIED = 6
UBUS_STATUS_TIMEOUT = 7
UBUS_STATUS_NOT_SUPPORTED = 8
UBUS_STATUS_UNKNOWN_ERROR = 9
UBUS_STATUS_CONNECTION_FAILED = 10

UBUS_SYSTEM_OBJECT_EVENT = 1

STATUS_NAMES = {
    UBUS_STATUS_OK: "OK",
    UBUS_STATUS_INVALID_COMMAND: "INVALID_COMMAND",
    UBUS_STATUS_INVALID_ARGUMENT: "INVALID_ARGUMENT",
    UBUS_STATUS_METHOD_NOT_FOUND: "METHOD_NOT_FOUND",
    UBUS_STATUS_NOT_FOUND: "NOT_FOUND",
    UBUS_STATUS_NO_DATA: "NO_DATA",
    UBUS_STATUS_PERMISSION_DENIED: "PERMISSION_DENIED",
    UBUS_STATUS_TIMEOUT: "TIMEOUT",
    UBUS_STATUS_NOT_SUPPORTED: "NOT_SUPPORTED",
    UBUS_STATUS_UNKNOWN_ERROR: "UNKNOWN_ERROR",
    UBUS_STATUS_CONNECTION_FAILED: "CONNECTION_FAILED",
}


class UbusError(Exception):
    """Nonzero ubus status (optionally carrying a human message)."""

    def __init__(self, status: int, msg: str = "") -> None:
        self.status = status
        self.msg = msg
        name = STATUS_NAMES.get(status, str(status))
        super().__init__(f"ubus error {name}" + (f": {msg}" if msg else ""))


class RestError(UbusError):
    """A REST call the gateway refused; ``http`` is its HTTP status (401: the
    token is unknown or expired, 403: the role is not allowed)."""

    def __init__(self, http: int, status: int, msg: str = "") -> None:
        super().__init__(status, msg)
        self.http = http


# ── blob / blobmsg codec ───────────────────────────────────────────────
BLOB_ATTR_EXTENDED = 0x80000000
BLOB_ATTR_LEN_MASK = 0x00FFFFFF
BLOB_ATTR_ID_SHIFT = 24

BLOBMSG_TYPE_UNSPEC = 0
BLOBMSG_TYPE_ARRAY = 1
BLOBMSG_TYPE_TABLE = 2
BLOBMSG_TYPE_STRING = 3
BLOBMSG_TYPE_INT64 = 4
BLOBMSG_TYPE_INT32 = 5
BLOBMSG_TYPE_INT16 = 6
BLOBMSG_TYPE_INT8 = 7  # also BOOL
BLOBMSG_TYPE_DOUBLE = 8


def _pad(data: bytes, align: int) -> bytes:
    rem = len(data) % align
    return data + b"\x00" * (align - rem if rem else 0)


def _pad_len(n: int, align: int) -> int:
    rem = n % align
    return n + (align - rem if rem else 0)


# stored attr length ALWAYS includes the 4-byte attr header (blob.h:
# blob_len() = stored - 4); the blobmsg name header pads to 4 bytes
# (BLOBMSG_ALIGN = 2), verified byte-for-byte against real libubox output.
def blob_attr(blob_id: int, payload: bytes) -> bytes:
    """Plain blob attr: BE u32 (id<<24 | len) + payload padded to 4,
    len counting header + payload."""
    return struct.pack(">I", (blob_id << BLOB_ATTR_ID_SHIFT) | (len(payload) + 4)) + _pad(payload, 4)


def blobmsg_attr(msg_type: int, name: Optional[str], value: bytes) -> bytes:
    """blobmsg attr (extended): BE u32 (EXT | type<<24 | len) + name header
    (u16 namelen + name incl NUL, padded to 4) + value. Array elements pass
    name=None -> namelen 0 (still an extended attr, 4-byte header)."""
    if name is None:
        hdr = b"\x00\x00\x00\x00"
    else:
        hdr = _pad(struct.pack(">H", len(name)) + name.encode() + b"\x00", 4)
    word = struct.pack(">I", (BLOB_ATTR_EXTENDED | (msg_type << BLOB_ATTR_ID_SHIFT))
                       | (len(hdr) + len(value) + 4))
    return _pad(word + hdr + value, 4)


def _encode_value(v: Any) -> tuple[int, bytes]:
    """Python value -> (blobmsg_type, wire value)."""
    if isinstance(v, bool):
        return BLOBMSG_TYPE_INT8, struct.pack(">B", 1 if v else 0)
    if isinstance(v, int):
        if -0x80000000 <= v <= 0xFFFFFFFF:
            # unsigned packing like blobmsg_add_u32 (real ubusd assigns
            # object ids across the whole u32 space)
            return BLOBMSG_TYPE_INT32, struct.pack(">I", v & 0xFFFFFFFF)
        return BLOBMSG_TYPE_INT64, struct.pack(">q", v)
    if isinstance(v, float):
        bits = struct.unpack("<Q", struct.pack("<d", v))[0]
        return BLOBMSG_TYPE_DOUBLE, struct.pack(">Q", bits)
    if isinstance(v, str):
        return BLOBMSG_TYPE_STRING, v.encode() + b"\x00"
    raise TypeError(f"unencodable value: {v!r}")


def encode_field(name: str, value: Any) -> bytes:
    """One named table field (recursing into dict/list). JSON null means
    "not given": the field is left out."""
    if value is None:
        return b""
    if isinstance(value, dict):
        inner = b"".join(encode_field(k, v) for k, v in value.items())
        return blobmsg_attr(BLOBMSG_TYPE_TABLE, name, inner)
    if isinstance(value, list):
        inner = b"".join(encode_element(item) for item in value)
        return blobmsg_attr(BLOBMSG_TYPE_ARRAY, name, inner)
    t, payload = _encode_value(value)
    return blobmsg_attr(t, name, payload)


def encode_element(value: Any) -> bytes:
    """One nameless array element (nested tables/lists recurse)."""
    if value is None:
        raise ValueError("null inside a list")
    if isinstance(value, dict):
        inner = b"".join(encode_field(k, v) for k, v in value.items())
        return blobmsg_attr(BLOBMSG_TYPE_TABLE, None, inner)
    if isinstance(value, list):
        inner = b"".join(encode_element(item) for item in value)
        return blobmsg_attr(BLOBMSG_TYPE_ARRAY, None, inner)
    t, payload = _encode_value(value)
    return blobmsg_attr(t, None, payload)


def encode_table(args: dict) -> bytes:
    """A blobmsg table body: concatenated named fields (what sits inside
    UBUS_ATTR_DATA of an invoke, and what blob_buf head children are)."""
    return b"".join(encode_field(k, v) for k, v in args.items())


def encode_body(reply: Union[dict, list]) -> bytes:
    """A method reply body. A list reply mirrors the C idiom
    blobmsg_open_array(&b, ""): one empty-named ARRAY attr wrapping the
    elements (ubus CLI prints it as a top-level JSON array)."""
    if isinstance(reply, list):
        return blobmsg_attr(BLOBMSG_TYPE_ARRAY, "",
                            b"".join(encode_element(item) for item in reply))
    return encode_table(reply)


def _iter_blob_attrs(data: bytes) -> Iterator[tuple[int, bool, bytes]]:
    """Iterate (id, extended, padded_payload) over a blob attr stream."""
    off = 0
    while off + 4 <= len(data):
        (word,) = struct.unpack_from(">I", data, off)
        total = word & BLOB_ATTR_LEN_MASK  # raw length incl 4-byte header
        if total < 4 or off + total > len(data):
            break
        ext = bool(word & BLOB_ATTR_EXTENDED)
        blob_id = (word & 0x7F000000) >> BLOB_ATTR_ID_SHIFT
        payload = data[off + 4: off + total]
        yield blob_id, ext, payload
        off += (total + 3) & ~3  # blob_pad_len


def decode_attrs(data: bytes, container: Optional[str] = None) -> Union[dict, list]:
    """Decode a blobmsg stream (table body or array body) into dict/list.

    container: 'table' or 'array' forces the shape for empty bodies
    ({} vs []). None (top level) additionally unwraps the C idiom of a
    single empty-named ARRAY/TABLE attr carrying the whole reply.
    """
    if container is None and data:
        first_off = 0
        if len(data) >= 4:
            (word,) = struct.unpack_from(">I", data, 0)
            total = word & BLOB_ATTR_LEN_MASK
            if total >= 4 and (total + 3 & ~3) == ((len(data) + 3) & ~3):
                (namelen,) = struct.unpack_from(">H", data, 4)
                blob_id = (word >> BLOB_ATTR_ID_SHIFT) & 0x7F
                if (word & BLOB_ATTR_EXTENDED and namelen == 0
                        and blob_id in (BLOBMSG_TYPE_ARRAY, BLOBMSG_TYPE_TABLE)
                        and total == len(data)):
                    value_off = 4 + _pad_len(2 + namelen + 1, 4)
                    return _decode_value(blob_id, data[value_off:total])  # type: ignore[return-value]

    named = False
    unnamed = False
    fields: list[tuple[str, Any]] = []
    items: list[Any] = []
    for _blob_id, ext, payload in _iter_blob_attrs(data):
        if ext:
            (namelen,) = struct.unpack_from(">H", payload, 0)
            name = payload[2: 2 + namelen].decode()
            value = payload[_pad_len(2 + namelen + 1, 4):]
            if name:
                named = True
                fields.append((name, _decode_value(_blob_id, value)))
            else:
                unnamed = True  # array element (namelen 0)
                items.append(_decode_value(_blob_id, value))
        else:
            unnamed = True
            items.append(_decode_value(_blob_id, payload))
    if named and not unnamed:
        return dict(fields)
    if unnamed and not named:
        return items
    if not named and not unnamed:
        return [] if container == "array" else {}
    out = dict(fields)  # mixed never happens in this codebase; keep everything
    out["__items__"] = items
    return out


def _decode_value(msg_type: int, value: bytes) -> Any:
    if msg_type == BLOBMSG_TYPE_STRING:
        return value.split(b"\x00", 1)[0].decode()
    if msg_type == BLOBMSG_TYPE_INT8:  # BOOL
        return bool(value[0]) if value else False
    if msg_type == BLOBMSG_TYPE_INT16:
        return struct.unpack(">h", value[:2])[0]
    if msg_type == BLOBMSG_TYPE_INT32:
        return struct.unpack(">i", value[:4])[0]
    if msg_type == BLOBMSG_TYPE_INT64:
        return struct.unpack(">q", value[:8])[0]
    if msg_type == BLOBMSG_TYPE_DOUBLE:
        return struct.unpack("<d", struct.pack("<Q", struct.unpack(">Q", value[:8])[0]))[0]
    if msg_type == BLOBMSG_TYPE_TABLE:
        return decode_attrs(value, container="table")
    if msg_type == BLOBMSG_TYPE_ARRAY:
        return decode_attrs(value, container="array")
    return value  # UNSPEC / unknown: raw bytes


def encode_message(msg_type: int, seq: int, peer: int, blob: bytes) -> bytes:
    """Full wire message: msghdr + blob stream (root attr wraps children)."""
    hdr = struct.pack("<BBHI", 0, msg_type, seq & 0xFFFF, peer & 0xFFFFFFFF)
    root = blob_attr(0, blob)  # blob_buf_init(&b, 0) head attr, id 0
    return hdr + root


class _Message:
    __slots__ = ("msg_type", "seq", "peer", "blob")

    def __init__(self, msg_type: int, seq: int, peer: int, blob: bytes) -> None:
        self.msg_type = msg_type
        self.seq = seq
        self.peer = peer
        self.blob = blob

    def attrs(self) -> dict[int, bytes]:
        """Top-level plain blob attrs by id (last one wins)."""
        out: dict[int, bytes] = {}
        for blob_id, _ext, payload in _iter_blob_attrs(self.blob):
            out[blob_id] = payload
        return out


class UbusConnection:
    """Synchronous ubus client over a unix socket (stdlib only).

    Mirrors libubus: HELLO on connect, INVOKE/LOOKUP requests, event
    register + send through the UBUS_SYSTEM_OBJECT_EVENT object, incoming
    events queued as (name, data) pairs. Events arriving while a request
    is in flight are kept, not dropped.
    """

    def __init__(self, path: Optional[str] = None, timeout: float = 30.0) -> None:
        self.path = path or os.environ.get("REGOGGLES_UBUS_SOCK") or UBUS_UNIX_SOCKET
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(timeout)
        self.sock.connect(self.path)
        self._seq = 0
        self.local_id = 0
        self._event_objid: Optional[int] = None
        self._events: collections.deque = collections.deque()
        self._hello()

    def close(self) -> None:
        self.sock.close()

    def __enter__(self) -> "UbusConnection":
        return self

    def __exit__(self, *exc: Any) -> None:
        self.close()

    # ── low-level IO ───────────────────────────────────────────────
    def _read_exact(self, n: int) -> bytes:
        buf = b""
        while len(buf) < n:
            chunk = self.sock.recv(n - len(buf))
            if not chunk:
                raise ConnectionError("ubus socket closed")
            buf += chunk
        return buf

    def _read_msg(self) -> _Message:
        hdr = self._read_exact(8)
        _ver, msg_type, seq, peer = struct.unpack("<BBHI", hdr)
        # first attr header tells the total blob length (root attr)
        (root_word,) = struct.unpack(">I", self._read_exact(4))
        blob_len = (root_word & BLOB_ATTR_LEN_MASK) - 4
        rest = self._read_exact(blob_len) if blob_len > 0 else b""
        return _Message(msg_type, seq, peer, rest)

    def _send_msg(self, msg_type: int, peer: int, blob: bytes) -> int:
        self._seq = (self._seq + 1) & 0xFFFF
        seq = self._seq
        self.sock.sendall(encode_message(msg_type, seq, peer, blob))
        return seq

    # ── protocol ───────────────────────────────────────────────────
    def _hello(self) -> None:
        seq = self._send_msg(UBUS_MSG_HELLO, 0, b"")
        msg = self._read_msg()
        while msg.msg_type != UBUS_MSG_HELLO:
            self._dispatch(msg)
            msg = self._read_msg()
        self.local_id = msg.peer

    def _dispatch(self, msg: _Message) -> None:
        """Route an unsolicited message (an event delivery)."""
        if msg.msg_type == UBUS_MSG_INVOKE and msg.peer == 0:
            attrs = msg.attrs()
            name = attrs.get(UBUS_ATTR_METHOD, b"").split(b"\x00")[0].decode()
            data = decode_attrs(attrs[UBUS_ATTR_DATA]) if UBUS_ATTR_DATA in attrs else {}
            self._events.append((name, data))

    def _wait_reply(self, seq: int) -> tuple[Optional[_Message], list[_Message]]:
        """Pump until the STATUS reply for seq arrives; return (status, data msgs)."""
        data_msgs: list[_Message] = []
        while True:
            msg = self._read_msg()
            if msg.seq == seq and msg.msg_type == UBUS_MSG_DATA:
                data_msgs.append(msg)
                continue
            if msg.seq == seq and msg.msg_type == UBUS_MSG_STATUS:
                return msg, data_msgs
            self._dispatch(msg)

    def invoke(self, objid: int, method: str, args: Optional[dict] = None) -> dict:
        """INVOKE; returns the reply table, raises UbusError on failure."""
        blob = blob_attr(UBUS_ATTR_OBJID, struct.pack(">I", objid))
        blob += blob_attr(UBUS_ATTR_METHOD, method.encode() + b"\x00")
        # DATA must ALWAYS be present — service-side libubus rejects
        # invokes without it (libubus-obj.c: !attr[UBUS_ATTR_DATA] ->
        # INVALID_ARGUMENT), matching the stock ubus CLI.
        blob += blob_attr(UBUS_ATTR_DATA, encode_table(args or {}))
        seq = self._send_msg(UBUS_MSG_INVOKE, objid, blob)
        status_msg, data_msgs = self._wait_reply(seq)
        status = 0
        if UBUS_ATTR_STATUS in status_msg.attrs():
            (status,) = struct.unpack(">i", status_msg.attrs()[UBUS_ATTR_STATUS][:4])
        if status != UBUS_STATUS_OK:
            raise UbusError(status)
        for m in data_msgs:
            attrs = m.attrs()
            if UBUS_ATTR_DATA in attrs:
                return decode_attrs(attrs[UBUS_ATTR_DATA])  # type: ignore[return-value]
        return {}

    def lookup(self, path: str) -> Optional[int]:
        """LOOKUP one path; objid or None when absent."""
        blob = blob_attr(UBUS_ATTR_OBJPATH, path.encode() + b"\x00")
        seq = self._send_msg(UBUS_MSG_LOOKUP, 0, blob)
        status_msg, data_msgs = self._wait_reply(seq)
        for m in data_msgs:
            attrs = m.attrs()
            if UBUS_ATTR_OBJID in attrs:
                (objid,) = struct.unpack(">I", attrs[UBUS_ATTR_OBJID][:4])
                return objid
        return None

    def list_objects(self) -> list[str]:
        """LOOKUP all objects; returns their paths."""
        seq = self._send_msg(UBUS_MSG_LOOKUP, 0, b"")
        _status, data_msgs = self._wait_reply(seq)
        paths = []
        for m in data_msgs:
            attrs = m.attrs()
            if UBUS_ATTR_OBJPATH in attrs:
                paths.append(attrs[UBUS_ATTR_OBJPATH].split(b"\x00")[0].decode())
        return paths

    def lookup_signatures(self, pattern: str = "*") -> dict[str, dict]:
        """LOOKUP a path pattern WITH signatures: {path: {method:
        {arg: blobmsg type}}}. `ubus list -v` reads the same reply."""
        blob = blob_attr(UBUS_ATTR_OBJPATH, pattern.encode() + b"\x00")
        seq = self._send_msg(UBUS_MSG_LOOKUP, 0, blob)
        _status, data_msgs = self._wait_reply(seq)
        out: dict[str, dict] = {}
        for m in data_msgs:
            attrs = m.attrs()
            if UBUS_ATTR_OBJPATH not in attrs or UBUS_ATTR_SIGNATURE not in attrs:
                continue
            path = attrs[UBUS_ATTR_OBJPATH].split(b"\x00")[0].decode()
            sig = decode_attrs(attrs[UBUS_ATTR_SIGNATURE])
            out[path] = sig if isinstance(sig, dict) else {}
        return out

    # ── events ─────────────────────────────────────────────────────
    def register_events(self, pattern: str = "*") -> int:
        """Register an anonymous event-listener object (libubus
        ubus_register_event_handler flow) and subscribe it to pattern."""
        seq = self._send_msg(UBUS_MSG_ADD_OBJECT, 0, b"")
        status_msg, data_msgs = self._wait_reply(seq)
        objid = 0
        for m in data_msgs:
            attrs = m.attrs()
            if UBUS_ATTR_OBJID in attrs:
                (objid,) = struct.unpack(">I", attrs[UBUS_ATTR_OBJID][:4])
        if not objid:
            raise UbusError(UBUS_STATUS_UNKNOWN_ERROR, "ADD_OBJECT gave no id")
        self._event_objid = objid
        # "register" requires BOTH object and pattern (ubusd_event.c)
        self.invoke(UBUS_SYSTEM_OBJECT_EVENT, "register",
                    {"object": objid, "pattern": pattern})
        return objid

    def send_event(self, name: str, data: Optional[dict] = None) -> None:
        """ubus_send_event flow: invoke "send" on the event object with
        {"id": name, "data": <payload table>}."""
        payload = encode_table({"id": name, "data": data or {}})
        blob = blob_attr(UBUS_ATTR_OBJID, struct.pack(">I", UBUS_SYSTEM_OBJECT_EVENT))
        blob += blob_attr(UBUS_ATTR_METHOD, b"send\x00")
        blob += blob_attr(UBUS_ATTR_DATA, payload)
        seq = self._send_msg(UBUS_MSG_INVOKE, UBUS_SYSTEM_OBJECT_EVENT, blob)
        status_msg, _ = self._wait_reply(seq)
        if UBUS_ATTR_STATUS in status_msg.attrs():
            (status,) = struct.unpack(">i", status_msg.attrs()[UBUS_ATTR_STATUS][:4])
            if status != UBUS_STATUS_OK:
                raise UbusError(status)

    def events(self, timeout: Optional[float] = None) -> Iterator[tuple[str, dict]]:
        """Yield queued event deliveries (name, payload).

        With timeout set, stops after timeout seconds of wall time; without,
        yields until the socket closes. Call register_events() first.
        """
        import time

        orig_timeout = self.sock.gettimeout()
        deadline = time.monotonic() + timeout if timeout is not None else None
        try:
            while True:
                if self._events:
                    yield self._events.popleft()
                    continue
                if deadline is not None and time.monotonic() >= deadline:
                    return
                self.sock.settimeout(0.2)
                try:
                    msg = self._read_msg()
                    self._dispatch(msg)
                except socket.timeout:
                    continue
                except (BlockingIOError, ConnectionError, OSError):
                    return
        finally:
            self.sock.settimeout(orig_timeout)
