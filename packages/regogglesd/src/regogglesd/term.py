"""Interactive shell over WebSocket (`/v1/term`) — the console's terminal.

One connection = one PTY session running `/bin/sh -i` (root, same as the
serial console). Frames are JSON text (the codec subset /v1/events uses):
  client → server: {"a": "in", "d": "<base64 stdin bytes>"}
                   {"a": "resize", "cols": N, "rows": N}
  server → client: {"a": "out", "d": "<base64 pty bytes>"}
                   {"a": "exit", "code": N}

Same trust model as the REST plane: v1 is unauthenticated on an isolated
network (a tracked open item) — a root shell is exactly what the serial
console already is, and `REGOGGLESD_NO_TERM=1` unregisters the route.
Bounded by TERM_MAX_SESSIONS so one browser tab storm cannot fork the box.
"""
from __future__ import annotations

import base64
import fcntl
import json
import os
import pty
import select
import signal
import socket
import struct
import threading
import termios

from regoggles import ws as ws_codec

from .httpd import Request

TERM_MAX_SESSIONS = 2
TERM_ENV = {"TERM": "xterm-256color", "PS1": "\\w # ", "HOME": "/root",
            "PATH": "/usr/bin:/usr/sbin:/bin:/sbin"}
_sessions = 0
_sessions_lock = threading.Lock()


def make_term_handler():
    """httpd WsHandler closure: GET /v1/term."""

    def handler(conn, req: Request, leftover: bytes) -> None:
        global _sessions
        response = ws_codec.server_handshake_response(req)
        if response is None:
            conn.sendall(b"HTTP/1.1 400 Bad Request\r\n"
                         b"Content-Type: application/json\r\n"
                         b"Connection: close\r\nContent-Length: 44\r\n\r\n"
                         b'{"error": "E_INVAL", "message": "bad upgrade"}')
            return
        with _sessions_lock:
            if _sessions >= TERM_MAX_SESSIONS:
                conn.sendall(b"HTTP/1.1 503 Busy\r\n"
                             b"Content-Type: application/json\r\n"
                             b"Connection: close\r\nContent-Length: 43\r\n\r\n"
                             b'{"error": "E_BUSY", "message": "term busy"}')
                return
            _sessions += 1
        try:
            conn.sendall(response)
            _session(conn, leftover)
        finally:
            with _sessions_lock:
                _sessions -= 1
            try:
                conn.close()
            except OSError:
                pass

    return handler


def _session(conn, leftover: bytes) -> None:
    pid, fd = pty.fork()
    if pid == 0:  # child: the shell replaces us; never returns here on exec
        os.environ.clear()
        os.environ.update(TERM_ENV)
        os.execv("/bin/sh", ["-sh"])
        os._exit(127)  # pragma: no cover - exec failed

    stop = threading.Event()
    link_down = threading.Event()  # set before the close handshake: the pty
    # reader must not race a data frame past the close

    def kill_child() -> None:
        stop.set()
        try:
            os.kill(pid, signal.SIGHUP)
        except ProcessLookupError:
            pass

    def pty_reader() -> None:
        """Drain the pty into out-frames until EOF/kill."""
        try:
            while not stop.is_set():
                r, _, _ = select.select([fd], [], [], 0.2)
                if not r:
                    continue
                try:
                    data = os.read(fd, 65536)
                except OSError:
                    break
                if not data:
                    break
                if link_down.is_set():
                    continue
                frame = json.dumps(
                    {"a": "out", "d": base64.b64encode(data).decode()})
                conn.sendall(ws_codec.encode_frame(ws_codec.OP_TEXT,
                                                   frame.encode()))
        except OSError:
            pass
        finally:
            kill_child()

    reader = threading.Thread(target=pty_reader, daemon=True)
    reader.start()

    # WS reader loop (this thread): decode client frames, act, never block
    buf = leftover
    exit_code = 0
    close_sent = False  # after the close handshake no data frame may follow
    try:
        conn.settimeout(0.5)
        while not stop.is_set():
            decoded = ws_codec.decode_frame(buf)
            if decoded is None:
                try:
                    chunk = conn.recv(65536)
                except socket.timeout:
                    continue  # idle poll: keep waiting (socket.timeout ⊂ OSError)
                except OSError:
                    break
                if not chunk:
                    break
                buf += chunk
                continue
            _fin, opcode, masked, payload, consumed = decoded
            buf = buf[consumed:]
            if not masked:
                break
            if opcode == ws_codec.OP_CLOSE:
                link_down.set()
                try:
                    conn.sendall(ws_codec.encode_frame(ws_codec.OP_CLOSE,
                                                       payload))
                except OSError:
                    pass
                close_sent = True
                break
            if opcode == ws_codec.OP_PING:
                conn.sendall(ws_codec.encode_frame(ws_codec.OP_PONG, payload))
                continue
            if opcode != ws_codec.OP_TEXT:
                break
            if not _client_action(conn, fd, pid, payload):
                break
    except OSError:
        pass
    finally:
        kill_child()
        reader.join(timeout=2)
        try:
            _, status = os.waitpid(pid, os.WNOHANG)
            if _ == 0:  # still alive: HUP then reap
                os.kill(pid, signal.SIGKILL)
                _, status = os.waitpid(pid, 0)
            exit_code = os.waitstatus_to_exitcode(status)
        except (OSError, ChildProcessError, ValueError):
            pass
        try:
            os.close(fd)
        except OSError:
            pass
        if not close_sent:  # natural end: the peer still expects the exit
            try:
                frame = json.dumps({"a": "exit", "code": exit_code})
                conn.sendall(ws_codec.encode_frame(ws_codec.OP_TEXT,
                                                   frame.encode()))
            except OSError:
                pass


def _client_action(conn, fd: int, pid: int, payload: bytes) -> bool:
    try:
        msg = json.loads(payload)
    except ValueError:
        return False
    action = msg.get("a")
    try:
        if action == "in":
            os.write(fd, base64.b64decode(msg.get("d", "")))
        elif action == "resize":
            cols = max(2, min(500, int(msg.get("cols", 80))))
            rows = max(2, min(200, int(msg.get("rows", 24))))
            winsize = struct.pack("HHHH", rows, cols, 0, 0)
            fcntl.ioctl(fd, termios.TIOCSWINSZ, winsize)
            try:  # let the foreground process group notice (SIGWINCH)
                os.killpg(pid, signal.SIGWINCH)
            except OSError:
                pass
        else:
            return False
    except (OSError, ValueError, TypeError):
        return False
    return True
