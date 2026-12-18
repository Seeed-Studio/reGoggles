"""python3 -m regogglesd — device-side REST/WebSocket application layer.

Binds HTTP on --listen (default 0.0.0.0:80) and forwards /v1/call onto the
ubus bus via the pure-Python wire client. With an explicit port of 0 the
chosen port is printed as `LISTEN <host> <port>` on stdout (tests and bench
parse it; the init script pins a fixed port).

M1 port note (2026-11-16): deliberately carried over
from the legacy reGoogles tree — the HTTP core (call/manifest/sysstat/
events WS) and the auth gate plumbing. NOT compiled in yet: the PTY
terminal (/v1/term), the zeroclaw agent plane (/v1/agent/*) and the OTA
upload stream route — they return with their milestones (sysd, agent, otad).
"""
from __future__ import annotations

import argparse
import json
import os
import sys
import threading
import time

from regoggles.ubus_wire import UbusError

from .auth import Auth, AuthError, token_from_request
from .errors import rest_error
from .events import EventBridge
from . import files, logs, report
from .httpd import HttpServer, MAX_CONNECTIONS, Request
from .manifest import build_manifest
from .stats_events import start_stats_publisher
from .ble import start_ble_bridge, ble_bridge
from .stats_events import snapshot as stats_snapshot
from .sysstat import sysstat
from .term import make_term_handler
from .upload import make_upload_handler, make_music_upload_handler
from .imu_events import ImuLive
from .capture import Capture
from .firstboot import FIRST_BOOT_ALLOW as _FIRST_BOOT_ALLOW
from .streamcap import StreamCap
from .thermal import Thermal, refusal
from .ubus import ArgError, LocalError, UbusGateway
from .ws import make_ws_handler


# Methods only the Bluetooth pipe may run: a persistent paired-device token
# is minted by the phone that holds the paired, encrypted link; over HTTP a
# captured session token must not be able to mint more of them.
BLE_ONLY = {("regoggles.auth", "auth.token.issue")}


def _handle_call(gateway: UbusGateway, auth: Auth, req: Request,
                 thermal: Thermal | None = None,
                 streamcap: StreamCap | None = None) -> tuple[int, dict]:
    try:
        payload = _parse_call_body(req)
    except _BadCall as e:
        return 400, {"error": "E_INVAL", "message": str(e)}
    # per-method role gate (viewer is read-only; see auth.VIEWER_ALLOW).
    # auth.login is the one public method: without it a client could never
    # get a token in the first place
    token = token_from_request(req.headers, req.query)
    obj, method = payload["object"], payload["method"]
    public = (obj, method) == ("regoggles.auth", "auth.login")
    session = None
    if not (public and not token):
        try:
            session = auth.check(token, f"{obj}.{method}", req.path)
        except AuthError as e:
            return e.status, {"error": "E_PERM", "message": e.message}
        if session.get("must_change_password") and (obj, method) not in _FIRST_BOOT_ALLOW:
            return 403, {"error": "E_PERM", "message": "the default password must be changed first",
                         "must_change_password": True}
    if (obj, method) in BLE_ONLY:
        return 403, {"error": "E_PERM",
                     "message": "auth.token.issue runs over the Bluetooth pipe only "
                                "(the paired link is the credential)"}
    if (obj, method) == ("regoggles.auth", "auth.check") and not payload["args"].get("token"):
        # who am I: the session this request's token was just validated to
        # (with a token argument it stays sysd's "is that token valid")
        return 200, {"result": {"user": session["user"], "role": session["role"],
                                "must_change_password": bool(session.get("must_change_password"))}}
    args = payload["args"]
    if streamcap is not None:
        # only this process knows the caller's link: the stream height cap
        # goes in for a client that is not the USB host
        args = streamcap.inject(payload["object"], payload["method"], args, req.peer_ip)
    try:
        result = gateway.call(payload["object"], payload["method"], args)
        if (payload["object"], payload["method"]) in (("regoggles.auth", "auth.logout"),
                                                       ("regoggles.auth", "auth.password.set")):
            auth.forget(token)      # the session facts may have changed
        if (payload["object"], payload["method"]) == ("regoggles.bt", "bt.devices.forget"):
            auth.forget_all()       # every paired-device token died with the bonds
        if (payload["object"], payload["method"]) == ("regoggles.system", "sys.stream.set") \
                and streamcap is not None:
            streamcap.refresh()      # the event may still be on its way; the next start must see it
    except ArgError as e:
        return 400, {"error": "E_INVAL", "message": str(e)}
    except LocalError as e:
        return e.status, _envelope(e.status, e.error, e.message, payload, extra=e.extra)
    except (TypeError, ValueError) as e:      # an unencodable argument value
        return 400, {"error": "E_INVAL", "message": str(e)[:120]}
    except UbusError as e:
        if (payload["object"], payload["method"]) == ("regoggles.auth", "auth.login") and e.status == 6:
            # sysd answers PERMISSION_DENIED for wrong credentials: that is
            # bad credentials (401), not a role problem (403)
            return 401, {"error": "E_PERM", "message": "bad credentials"}
        name, http = rest_error(e.status)
        msg, extra = refusal(payload["object"], payload["method"], http, thermal) \
            if thermal is not None else ("", {})
        return http, _envelope(http, name, msg or e.msg, payload, gateway, extra)
    if (payload["object"], payload["method"]) == ("regoggles.system", "sys.usb.mode") \
            and isinstance(result, dict) and result.get("host_ip"):
        # which path this client rides on: only the gateway knows the peer.
        # The USB host holds host_ip; a Wi-Fi client comes from the hotspot's
        # DHCP pool — switching adb drops a client that arrived over USB
        result["via_usb"] = req.peer_ip == result["host_ip"]
    return 200, {"result": _fill_device(result, req.local_ip)}


# every error says what happened in words: a daemon's empty message gets
# the meaning of its status, a missing method its name
_ERROR_MESSAGE = {
    400: "invalid argument",
    403: "not allowed for this role",
    409: "not possible in the current state",
    500: "internal error",
    501: "not supported on this device",
    502: "no answer from the service",
    504: "the method did not answer in time",
}


def _envelope(http: int, error: str, message: str, payload: dict, gateway=None,
              extra: dict | None = None) -> dict:
    msg = (message or "").strip() or _ERROR_MESSAGE.get(http, "error")
    if http == 404 and not (message or "").strip():
        # a declared method answering NOT_FOUND means the thing it was
        # asked for is missing (session, file, name) — not the method
        obj, method = payload["object"], payload["method"]
        local = gateway is not None and (obj, method) in gateway._local
        declared = local or (gateway is not None and method in gateway._signature(obj))
        msg = "not found" if declared else "no such method: %s.%s" % (obj, method)
    return {"error": error, "message": msg, **(extra or {})}


def _fill_device(result, ip: str):
    """Replies name the device as `<device>` where the address depends on
    how the client reached it (rtsp://<device>:8554/ch0): fill in the
    address this request used."""
    if not ip:
        return result
    if isinstance(result, str):
        return result.replace("<device>", ip)
    if isinstance(result, list):
        return [_fill_device(v, ip) for v in result]
    if isinstance(result, dict):
        return {k: _fill_device(v, ip) for k, v in result.items()}
    return result


class _BadCall(Exception):
    pass


MAX_JSON_DEPTH = 32


def _too_deep(data: bytes, limit: int = MAX_JSON_DEPTH) -> bool:
    """Bracket depth outside strings. json.loads on a deep body blows the
    small musl thread stack before Python's own recursion limit fires."""
    depth = 0
    in_str = esc = False
    for c in data:
        if in_str:
            if esc:
                esc = False
            elif c == 0x5C:
                esc = True
            elif c == 0x22:
                in_str = False
            continue
        if c == 0x22:
            in_str = True
        elif c in (0x7B, 0x5B):
            depth += 1
            if depth > limit:
                return True
        elif c in (0x7D, 0x5D):
            depth -= 1
    return False


def _parse_call_body(req: Request) -> dict:
    import json

    if not req.body:
        raise _BadCall("empty body")
    if _too_deep(req.body):
        raise _BadCall("JSON nested deeper than %d levels" % MAX_JSON_DEPTH)
    try:
        payload = json.loads(req.body)
    except (ValueError, RecursionError) as e:      # RecursionError: nesting too deep
        raise _BadCall(f"malformed JSON: {e}") from e
    if not isinstance(payload, dict):
        raise _BadCall("body must be a JSON object")
    obj, method, args = payload.get("object"), payload.get("method"), payload.get("args", {})
    if not isinstance(obj, str) or not obj:
        raise _BadCall("object must be a non-empty string")
    if not isinstance(method, str) or not method:
        raise _BadCall("method must be a non-empty string")
    if not isinstance(args, dict):
        raise _BadCall("args must be a JSON object")
    return {"object": obj, "method": method, "args": args}


# the consoles on disk, one directory per package: the user console at /,
# the debug console behind an unlisted path (nothing links to it)
CONSOLE_DIR = "/usr/share/regoggles/console"
DEBUG_CONSOLE_DIR = "/usr/share/regoggles/console-debug"
DEBUG_CONSOLE_PATH = "/debug"
TOF_FRAME_FILE = "/tmp/regoggles-tof/frame.bin"   # tofd's latest frame



def build_server(gateway: UbusGateway, host: str, port: int,
                 bridge: EventBridge | None = None,
                 auth: Auth | None = None) -> HttpServer:
    """Route table for the daemon (importable so bench/tests can reuse it)."""
    if bridge is None:
        bridge = EventBridge(gateway.path)  # same bus, own socket
    imu_live = ImuLive(bridge)
    thermal = Thermal(gateway)
    streamcap = StreamCap(gateway)
    capture = Capture(gateway, imu_live, thermal)
    # a session or track that changed state must show up on the very next
    # listing, cached or not
    bridge.add_hook(files.note_event)
    bridge.add_hook(thermal.on_event)   # first: the level is current when capture looks
    bridge.add_hook(streamcap.on_event)
    bridge.add_hook(capture.on_event)
    bridge.start()
    streamcap.refresh()      # the first start after boot must not open on a guess
    # a session the previous gateway left recording is over
    threading.Thread(target=capture.sweep, daemon=True, name="capture-sweep").start()
    # periodic sys.stats (temp/mem/load/cpu%) on the same bridge;
    # REGOGGLESD_STATS_PERIOD=0 disables
    start_stats_publisher(bridge, gateway)
    # BLE transparent pipe (/dev/wq_bt) rides in-process through the
    # same gateway — REGOGGLESD_NO_BLE=1 to disable (node-absent is
    # tolerated: the reader retries until the driver shows up)
    ble = start_ble_bridge(gateway, bridge, thermal, streamcap)
    if auth is None:
        auth = Auth(enabled=False)  # tests/bench default; the CLI enables it

    # ── gateway-owned methods ──────────────────────────────────────
    # Rule 2 holds for what lives in this process too: the file library,
    # the event taps and the BLE bridge answer through /v1/call like any
    # daemon object (same packet on BLE). REST keeps no control route.
    def sensor_live_start(a: dict) -> dict:
        return imu_live.start(int(a.get("id", 0)), int(a.get("odr", 240)))

    def sensor_live_stop(a: dict) -> dict:
        # without an id: every live IMU
        return imu_live.stop(int(a["id"]) if "id" in a else None)

    def files_delete(a: dict) -> dict:
        rid = str(a.get("id", ""))
        if not rid:
            raise LocalError(400, "E_INVAL", "id required")
        status, body = files.delete_recording(rid)
        if status != 200:
            raise LocalError(status, body.get("error", "E_INTERNAL"),
                             body.get("message", ""))
        return body

    def files_list(a: dict) -> dict:
        try:
            limit, offset = files.page_args(a)
        except ValueError as e:
            raise LocalError(400, "E_INVAL", str(e)) from None
        return files.list_recordings(limit=limit, offset=offset)

    def files_purge(a: dict) -> dict:
        older = a.get("older_than_s")
        keep = a.get("keep_free_mb")
        all_c = bool(a.get("all", False))
        if older is None and keep is None and not all_c:
            raise LocalError(400, "E_INVAL", "older_than_s, keep_free_mb, or all required")
        try:
            older_i = int(older) if older is not None else None
            keep_i = int(keep) if keep is not None else None
        except (TypeError, ValueError):
            raise LocalError(400, "E_INVAL", "older_than_s and keep_free_mb must be integers") from None
        if (older_i is not None and older_i < 0) or (keep_i is not None and keep_i < 0):
            raise LocalError(400, "E_INVAL", "values must be >= 0")
        return files.purge_recordings(older_than_s=older_i, keep_free_mb=keep_i, all_closed=all_c)

    def log_tail(a: dict) -> dict:
        name = a.get("name")
        if not isinstance(name, str) or not name:
            raise LocalError(400, "E_INVAL", "name required")
        try:
            return logs.tail(name, a.get("lines"))
        except KeyError:
            raise LocalError(404, "E_NOENT", "no such log: %s" % name) from None
        except (TypeError, ValueError):
            raise LocalError(400, "E_INVAL", "lines must be an integer") from None

    def bt_with_bridge(result: dict) -> dict:
        """The BLE pipe lives in this process: its counters ride on
        bt.status, for every transport alike."""
        br = ble_bridge()
        return {**result, "bridge": br.status() if br else {"open": False}}

    gateway.add_local("regoggles.files", "files.list", files_list,
                      {"limit": "int", "offset": "int"})
    gateway.add_local("regoggles.files", "files.storage", lambda a: files.storage())
    gateway.add_local("regoggles.files", "files.delete", files_delete,
                      {"id": "string"})
    gateway.add_local("regoggles.files", "files.purge", files_purge,
                      {"older_than_s": "int", "keep_free_mb": "int", "all": "bool"})
    gateway.add_local("regoggles.log", "log.list", lambda a: logs.listing())
    gateway.add_local("regoggles.log", "log.tail", log_tail,
                      {"name": "string", "lines": "int"})
    gateway.add_local("regoggles.sensor", "sensor.live.start", sensor_live_start,
                      {"id": "int", "odr": "int"})
    gateway.add_local("regoggles.sensor", "sensor.live.stop", sensor_live_stop,
                      {"id": "int"})
    gateway.add_post("regoggles.bt", "bt.status", bt_with_bridge)
    if ble is not None:
        gateway.add_local("regoggles.bt", "bt.events", ble.events_method,
                          {"on": "bool", "filter": "array"})
    gateway.add_local("regoggles.capture", "capture.start", capture.start,
                      {"types": "array", "segment_s": "int", "duration_s": "int",
                       "imu_odr": "int", "audio_mode": "string", "enc": "bool",
                       "audio_mics": "array", "audio_gain_db": "int",
                       "video": "object", "tof_hz": "int", "tof_arrays": "string",
                       "auto_resume": "bool"})
    gateway.add_local("regoggles.capture", "capture.stop", capture.stop, {})
    gateway.add_local("regoggles.capture", "capture.status", capture.status, {})

    # the manifest and the OS snapshot are methods like everything else:
    # HTTP and BLE reach them through the same /v1/call (one control entry)
    def manifest(_args: dict) -> dict:
        return build_manifest(gateway, port)

    def stats(_args: dict) -> dict:
        out = sysstat()
        out.update(stats_snapshot())       # cpu/load/memory/temperature of the last tick
        return out
    gateway.add_local("regoggles.api", "api.manifest", manifest, {})
    gateway.add_local("regoggles.system", "sys.stats", stats, {})

    def files_export(req: Request):
        """GET /v1/files/export?ids=a,b — one zip, streamed (never on disk)."""
        status, name, chunks = files.export_sessions(req.query.get("ids", ""))
        return status, "application/zip", name, chunks

    def _log_summary() -> list[tuple[str, bytes]]:
        """What the logs alone cannot say: device state at bundle time."""
        def call(obj, method):
            try:
                return gateway.call(obj, method, {})
            except Exception as e:          # a wedged daemon must not sink the bundle
                return {"error": str(e)[:120]}
        dev = {"generated": time.strftime("%Y-%m-%d %H:%M:%S"),
               "sys.info": call("regoggles.system", "sys.info"),
               "wifi.status": call("regoggles.network.wifi", "wifi.status"),
               "ota.status": call("regoggles.ota", "ota.status"),
               "camera.status": call("regoggles.camera", "camera.status"),
               "audio.status": call("regoggles.audio", "audio.status")}
        try:
            kern = "\n".join(logs.tail("dmesg", 4000)["lines"])
        except Exception:
            kern = ""
        vers = report.versions(gateway)
        return [("system-info.txt", report.text(gateway, vers).encode(errors="replace")),
                ("versions.json", json.dumps(vers, indent=1, default=str).encode()),
                ("device.json", json.dumps(dev, indent=1, default=str).encode()),
                ("manifest.json", json.dumps(build_manifest(gateway), indent=1,
                                             default=str).encode()),
                ("dmesg.txt", kern.encode(errors="replace"))]

    def system_report(req: Request):
        """GET /v1/system/report: every version and the device state as one
        text — the thing a user pastes into a bug report (same access as the
        log bundle: it carries the dmesg-free state, no logs)."""
        try:
            auth.check(token_from_request(req.headers, req.query),
                       "regoggles.log.log.bundle", req.path)
        except AuthError as e:
            return e.status, "application/json", {"error": "E_PERM",
                                                  "message": e.message}, None
        body = report.text(gateway).encode(errors="replace")
        return (200, "text/plain; charset=utf-8",
                "regoggles-system-%s.txt" % time.strftime("%Y%m%d-%H%M%S"),
                (body[i:i + 8192] for i in range(0, len(body), 8192)))

    def log_bundle(req: Request):
        try:
            auth.check(token_from_request(req.headers, req.query),
                       "regoggles.log.log.bundle", req.path)
        except AuthError as e:
            return e.status, "application/json", {"error": "E_PERM",
                                                  "message": e.message}, None
        return logs.bundle(_log_summary())

    def files_download(req: Request):
        return files.resolve_file(req.query.get("id", ""), req.query.get("name", ""))

    def download_rate(req: Request) -> int:
        """Bytes/s for one download or export; 0 = uncapped. The thermal
        policy's pace applies to a client that is not on the USB cable: the
        limit is about the Wi-Fi radio's heat, and sys.usb.mode names the
        one address that is."""
        cap = thermal.down_limit()
        if not cap:
            return 0
        try:
            host = gateway.call("regoggles.system", "sys.usb.mode", {}).get("host_ip")
        except Exception:
            host = None
        return 0 if host and req.peer_ip == host else cap

    def tof_frame(req: Request):
        # the latest ToF frame as tofd wrote it (absent while not streaming → 404)
        return 200, "application/octet-stream", TOF_FRAME_FILE, ""

    def upload(req: Request, chunks) -> tuple[int, dict]:
        # operator-and-up: viewer may not push images (any-method probe
        # against the install permission, same as legacy)
        try:
            auth.check(token_from_request(req.headers, req.query),
                       "regoggles.ota.ota.install.local", req.path)
        except AuthError as e:
            return e.status, {"error": "E_PERM", "message": e.message}
        return make_upload_handler()(req, chunks)

    def music_upload(req: Request, chunks) -> tuple[int, dict]:
        # operators and up (viewer may not fill the storage)
        try:
            auth.check(token_from_request(req.headers, req.query),
                       "regoggles.audio.audio.play", req.path)
        except AuthError as e:
            return e.status, {"error": "E_PERM", "message": e.message}
        return make_music_upload_handler()(req, chunks)

    # route-level gate: everything authenticated except the consoles —
    # a file below a console directory is answered before the gate (pages
    # and libraries carry no token and hold no secrets; the API behind
    # them is gated per method in _handle_call, /v1/term admin-gated).
    # "/" and /favicon.ico stay public so that a missing console package
    # is a 404, not a login prompt.
    # Admin-only routes checked by Auth.check against ADMIN_ONLY_ROUTES.
    # With auth disabled (M1 --no-auth) the gate is a pass-through.
    # /favicon.ico: browsers request it on every first visit even though
    # both pages carry an inline SVG data-URI icon — answer 204 publicly
    # instead of a 401 (the old favicon noise in browser consoles).
    # /v1/call passes the route gate unauthenticated: its per-method gate
    # in _handle_call is the enforcement, and auth.login must be reachable
    # without a token (that is how a client gets one)
    PUBLIC_PATHS = ("/", "/favicon.ico", "/v1/call")

    def favicon(req: Request) -> tuple[int, dict]:
        return 204, {}

    def gate(req: Request) -> None:
        if req.path in PUBLIC_PATHS:
            return
        token = token_from_request(req.headers, req.query)
        auth.check(token, "*", req.path)

    ws_routes = {"/v1/events": make_ws_handler(bridge)}
    # PTY web terminal (/term page, WS /v1/term; admin-only via the auth
    # gate, browsers pass the token in the query string). Kill switch:
    # REGOGGLESD_NO_TERM=1
    if os.environ.get("REGOGGLESD_NO_TERM") != "1":
        ws_routes["/v1/term"] = make_term_handler()

    # the consoles and, with the terminal, its page and libraries (the
    # device LAN may have no internet, so the browser loads xterm.js from
    # the device itself)
    static_dirs = [("/", CONSOLE_DIR, "index.html"),
                   (DEBUG_CONSOLE_PATH, DEBUG_CONSOLE_DIR, "console.html")]
    if "/v1/term" in ws_routes:
        static_dirs += [("/term", DEBUG_CONSOLE_DIR, "term.html"),
                        ("/vendor/", os.path.join(DEBUG_CONSOLE_DIR, "vendor"), None)]

    return HttpServer(host, port,
                      routes={
                          ("POST", "/v1/call"): lambda req: _handle_call(gateway, auth, req,
                                                                        thermal, streamcap),
                          ("GET", "/favicon.ico"): favicon,
                      },
                      file_routes={("GET", "/v1/files/download"): files_download,
                                  ("GET", "/v1/tof/frame.bin"): tof_frame},
                      chunk_routes={("GET", "/v1/files/export"): files_export,
                                    ("GET", "/v1/log/bundle"): log_bundle,
                                    ("GET", "/v1/system/report"): system_report},
                      ws_routes=ws_routes,
                      stream_routes={("POST", "/v1/ota/upload"): upload,
                                    ("POST", "/v1/audio/upload"): music_upload},
                      static_dirs=static_dirs,
                      auth_gate=gate,
                      rate_for=download_rate,
                      max_connections=int(
                          os.environ.get("REGOGGLES_MAX_CONNECTIONS",
                                         str(MAX_CONNECTIONS))))


def main(argv: list[str] | None = None) -> int:
    from . import __version__, publish_version

    publish_version()

    # survive the launching shell (init script, adb shell): busybox has no
    # setsid/nohup, and the shell's exit SIGHUPs its children — the C
    # services ignore SIGHUP for the same reason (board-verified: a daemon
    # (re)started from an adb shell died the moment the shell exited)
    import signal
    signal.signal(signal.SIGHUP, signal.SIG_IGN)

    ap = argparse.ArgumentParser(prog="regogglesd",
                                 description="reGoggles application layer (REST over ubus)")
    ap.add_argument("--listen", default="0.0.0.0:80", metavar="HOST:PORT",
                    help="HTTP bind address (default: %(default)s)")
    ap.add_argument("--ubus-sock", default=None,
                    help="ubus socket path (default: /var/run/ubus/ubus.sock or $REGOGGLES_UBUS_SOCK)")
    ap.add_argument("--ubus-timeout", type=float, default=5.0,
                    help="per-invoke ubus timeout in seconds (default: %(default)s)")
    ap.add_argument("--no-auth", action="store_true",
                    help="disable the account gate (dev/tests; credentials "
                         "still live in /etc/shadow — set with passwd)")
    ap.add_argument("--version", action="version", version=__version__)
    args = ap.parse_args(argv)

    host, _, port_s = args.listen.rpartition(":")
    if not host or not port_s.isdigit():
        ap.error(f"--listen must be HOST:PORT, got {args.listen!r}")
    explicit_port = int(port_s)

    gateway = UbusGateway(args.ubus_sock, timeout=args.ubus_timeout)
    auth = Auth(gateway=gateway, enabled=not args.no_auth)
    server = build_server(gateway, host, explicit_port, auth=auth)
    server.bind()
    if explicit_port == 0:
        print(f"LISTEN {host} {server.port}", flush=True)
    print(f"regogglesd {__version__}: listening on {host}:{server.port}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
