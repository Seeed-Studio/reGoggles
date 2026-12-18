"""Thin, reconnecting wrapper around the reGoggles PC/edge Python SDK.

The SDK (``packages/regoggles``) is the transport: HTTP ``/v1/call`` plus
WebSocket ``/v1/events``. This module adds what a long-running ROS node needs:
credentials from the environment, an atomically refreshed time anchor, a
background event pump with reconnect, and typed device errors.
"""
from __future__ import annotations

import http.client
import logging
import os
import sys
import threading
import time
from dataclasses import dataclass
from typing import Callable, Iterable, Optional

# Allow running from a source checkout without installing the SDK.
_SDK_PATH = os.environ.get("REGOGGLES_SDK_PATH")
if _SDK_PATH and _SDK_PATH not in sys.path:
    sys.path.append(_SDK_PATH)

from regoggles import Client  # noqa: E402
from regoggles.ubus_wire import UbusError  # noqa: E402

from .time_sync import Anchor, AnchorStore  # noqa: E402

LOG = logging.getLogger("regoggles_ros2.device")


# The REST gateway answers an unknown/expired session token with HTTP 401 and
# ``{"error": "E_PERM", "message": "not authenticated"}``; the PC SDK turns
# that envelope into ``UbusError`` without a ubus status, so the message is
# the only reliable marker on the host side.  A login rejected for bad
# credentials is *not* one of these: re-login cannot fix it.
_AUTH_MARKERS = ("not authenticated", "http 401", "unauthorized")


def _is_auth_error(exc: BaseException) -> bool:
    # RestError carries the HTTP status; older SDKs only left the message.
    if getattr(exc, "http", None) == 401:
        return True
    msg = (getattr(exc, "msg", "") or str(exc)).lower()
    return any(marker in msg for marker in _AUTH_MARKERS)


class DeviceError(RuntimeError):
    """A failed device call, with the ubus status when there is one.

    ``auth`` is True when the device rejected the session token (HTTP 401),
    as opposed to a permission/role error or a bad login.
    """

    def __init__(self, obj: str, method: str, status: Optional[int], message: str,
                 auth: bool = False, http: Optional[int] = None) -> None:
        self.obj = obj
        self.method = method
        self.status = status
        self.message = message or "device call failed"
        self.auth = auth
        self.http = http
        super().__init__(f"{obj}.{method}: {self.message}")

    @property
    def is_busy(self) -> bool:
        # ubus 5 = E_BUSY, 6 = E_PERM (the gateway maps 409 to status).
        return self.status == 5

    @property
    def is_not_found(self) -> bool:
        # The REST gateway drops the ubus status on some 404 envelopes and
        # only leaves the message, so accept both forms.
        return self.http == 404 or self.status == 4 \
            or "not found" in self.message.lower()

    @property
    def is_not_supported(self) -> bool:
        return self.status == 8


@dataclass
class DeviceConfig:
    host: str = "192.168.9.1"
    port: int = 80
    user: str = "root"
    password_env: str = "REGOGGLES_PW"
    token_env: str = "REGOGGLES_TOKEN"
    timeout: float = 20.0
    resync_period_s: float = 600.0
    # Refresh the 12 h session token this long before it expires, and never
    # attempt a re-login more often than this when calls keep failing (a
    # wrong password or an unreachable device must not turn into a storm).
    relogin_margin_s: float = 300.0
    relogin_min_interval_s: float = 5.0

    def password(self) -> Optional[str]:
        value = os.environ.get(self.password_env)
        if value:
            return value
        # Convenience for bench use: a 0600 file, never a tracked YAML key.
        for path in (os.environ.get("REGOGGLES_PW_FILE"),
                     os.path.expanduser("~/.regoggles_pw")):
            if not path:
                continue
            try:
                with open(path, "r", encoding="utf-8") as fh:
                    line = fh.readline().strip()
                if line:
                    return line
            except OSError:
                continue
        return None

    def token(self) -> Optional[str]:
        return os.environ.get(self.token_env) or None


class EventPump(threading.Thread):
    """Iterate the device WebSocket in the background and reconnect on loss.

    ``callback`` receives the raw ``{"event": ..., "data": ...}`` dict. It runs
    on the pump thread, so it must not block; ROS publishing is fine.
    ``reauth`` is called after every stream loss; returning True means the
    token was refreshed and the reconnect can happen immediately.
    """

    def __init__(
        self,
        client: Client,
        event_filter: Iterable[str],
        callback: Callable[[dict], None],
        name: str = "regoggles-events",
        reauth: Optional[Callable[[], bool]] = None,
    ) -> None:
        super().__init__(name=name, daemon=True)
        self._client = client
        self._filter = list(event_filter)
        self._callback = callback
        self._reauth = reauth
        self._stop = threading.Event()
        self._backoff = 1.0

    def run(self) -> None:
        while not self._stop.is_set():
            try:
                for event in self._client.events(self._filter):
                    if self._stop.is_set():
                        return
                    self._backoff = 1.0
                    try:
                        self._callback(event)
                    except Exception:  # noqa: BLE001 - a bad event must not kill the pump
                        LOG.exception("event callback failed for %s", event.get("event"))
            except Exception as exc:  # noqa: BLE001 - reconnect on any transport error
                if self._stop.is_set():
                    return
                refreshed = False
                if self._reauth is not None:
                    try:
                        refreshed = bool(self._reauth())
                    except Exception:  # noqa: BLE001 - a re-login failure must not kill the pump
                        LOG.exception("event stream re-login failed")
                if refreshed:
                    LOG.info("event stream lost (%s); token refreshed, reconnecting", exc)
                    self._backoff = 1.0
                else:
                    LOG.warning("event stream lost (%s); reconnecting in %.1fs",
                                exc, self._backoff)
                self._stop.wait(self._backoff)
                self._backoff = min(self._backoff * 2.0, 30.0)

    def stop(self) -> None:
        self._stop.set()


class DeviceClient:
    """One logged-in device connection shared by a node."""

    def __init__(self, config: DeviceConfig, client: Optional[Client] = None) -> None:
        self.config = config
        token = config.token()
        self._client = client or Client(
            host=config.host,
            port=config.port,
            token=token,
            timeout=config.timeout,
        )
        self._token = token
        self._lock = threading.RLock()
        self._auth_lock = threading.Lock()
        self._pumps: list[EventPump] = []
        self.anchors = AnchorStore()
        self.info: dict = {}
        self._closed = False
        self._did_login = False
        # Session-token bookkeeping: ``auth.login`` tokens idle-expire after
        # 12 h (sliding). We refresh ahead of the deadline and after any 401.
        self._token_gen = 0
        self._expires_mono: Optional[float] = None
        self._last_relogin = 0.0

    # ── connection ──────────────────────────────────────────────────────
    def connect(self, sync_time: bool = True) -> None:
        if not self._token:
            self._login()
        if sync_time:
            self.sync_time()
        else:
            self.refresh_anchor()

    def _set_transport_token(self, value: str) -> None:
        """Point the SDK's REST transport at ``value`` (empty = anonymous).

        ``auth.login`` is the one public call, but the SDK still attaches
        whatever Bearer token the transport holds — an expired one makes
        the gateway reject the login before the handler runs.  Clearing it
        first is what lets a re-login recover from an expired token.
        """
        transport = getattr(self._client, "_t", None)
        if transport is not None and hasattr(transport, "token"):
            transport.token = value

    def _login(self) -> None:
        """Log in with the configured password and adopt the new token."""
        pw = self.config.password()
        if not pw:
            raise DeviceError(
                "regoggles.auth", "auth.login", None,
                f"set ${self.config.password_env} (or ${self.config.token_env}) "
                "with the device password/token",
                auth=True,
            )
        transport = getattr(self._client, "_t", None)
        previous = getattr(transport, "token", "") if transport is not None else ""
        self._set_transport_token("")
        try:
            session = self._client.login(self.config.user, pw)
        except UbusError as exc:
            self._set_transport_token(previous)
            raise DeviceError("regoggles.auth", "auth.login", exc.status, exc.msg,
                              auth=True, http=getattr(exc, "http", None)) from exc
        except Exception:
            self._set_transport_token(previous)
            raise
        if session.get("must_change_password"):
            raise DeviceError(
                "regoggles.auth", "auth.login", None,
                "the device still uses its factory password; change it first "
                "(first-boot password gate)",
                auth=True,
            )
        token = session.get("token")
        if not token:
            raise DeviceError("regoggles.auth", "auth.login", None,
                              "auth.login returned no token", auth=True)
        self._token = token
        self._did_login = True
        ttl = session.get("expires_in")
        self._expires_mono = (time.monotonic() + float(ttl)) if ttl else None
        self._token_gen += 1
        LOG.info("logged in to %s as %s%s", self.config.host, self.config.user,
                 f" (token ttl {ttl}s)" if ttl else "")

    def _relogin(self, reason: str = "auth failure") -> bool:
        """Refresh the session token at most once per interval.

        Called from API calls and the event pump (several threads), so the
        interval check lives under ``_auth_lock`` and a failure is only
        logged: the caller still gets the original error.
        """
        if self._closed:
            return False
        if not self.config.password():
            return False
        with self._auth_lock:
            now = time.monotonic()
            if now - self._last_relogin < self.config.relogin_min_interval_s:
                return False
            self._last_relogin = now
            try:
                self._login()
            except DeviceError as exc:
                LOG.error("%s: re-login failed: %s", reason, exc)
                return False
        LOG.warning("%s: session token refreshed", reason)
        return True

    def _renew_if_expiring(self) -> None:
        if self._expires_mono is None:
            return
        if time.monotonic() >= self._expires_mono - self.config.relogin_margin_s:
            self._relogin("session token near expiry")

    def sync_time(self) -> None:
        """Make the device wall clock follow the host, then read the anchor."""
        self.call("regoggles.system", "sys.time.set", {"epoch_ms": int(time.time() * 1000)})
        self.refresh_anchor()

    def refresh_anchor(self) -> Anchor:
        self.info = self.call("regoggles.system", "sys.info", {})
        return self.anchors.update_from_info(self.info)

    # ── calls ───────────────────────────────────────────────────────────
    def call(self, obj: str, method: str, args: Optional[dict] = None,
             retries: int = 2) -> dict:
        network_left = retries
        auth_retried = False
        while True:
            self._renew_if_expiring()
            generation = self._token_gen
            try:
                with self._lock:
                    return self._client.call(obj, method, args or {})
            except UbusError as exc:
                auth = _is_auth_error(exc)
                if auth and not auth_retried and (
                        self._token_gen != generation
                        or self._relogin(f"{obj}.{method}")):
                    auth_retried = True
                    continue
                message = exc.msg
                if auth and not self.config.password():
                    message += (f"; session token rejected — set "
                                f"${self.config.password_env} for automatic re-login")
                raise DeviceError(obj, method, exc.status, message, auth=auth,
                                  http=getattr(exc, "http", None)) from exc
            except (OSError, http.client.HTTPException, TimeoutError) as exc:
                if network_left <= 0:
                    raise DeviceError(obj, method, None, f"network: {exc}") from exc
                network_left -= 1
                time.sleep(0.5 * (retries - network_left))

    def download_file(self, session_id: str, name: str, dest: str) -> int:
        auth_retried = False
        while True:
            self._renew_if_expiring()
            generation = self._token_gen
            try:
                with self._lock:
                    return self._client.download_file(session_id, name, dest)
            except UbusError as exc:
                auth = _is_auth_error(exc)
                if auth and not auth_retried and (
                        self._token_gen != generation
                        or self._relogin(f"download {name}")):
                    auth_retried = True
                    continue
                raise DeviceError("regoggles.files", "files.download", exc.status,
                                  exc.msg, auth=auth,
                                  http=getattr(exc, "http", None)) from exc
            except (OSError, http.client.HTTPException, TimeoutError) as exc:
                raise DeviceError("regoggles.files", "files.download", None,
                                  f"network: {exc}") from exc

    # ── events ──────────────────────────────────────────────────────────
    def start_events(self, event_filter: Iterable[str],
                     callback: Callable[[dict], None],
                     name: str = "regoggles-events") -> EventPump:
        pump = EventPump(self._client, event_filter, callback, name=name,
                         reauth=lambda: self._relogin("event stream lost"))
        pump.start()
        self._pumps.append(pump)
        return pump

    # ── shutdown ────────────────────────────────────────────────────────
    def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        for pump in self._pumps:
            pump.stop()
        self._pumps.clear()
        token = self._token
        if token and self._did_login:
            try:
                self._client.call("regoggles.auth", "auth.logout", {"token": token})
            except Exception:  # noqa: BLE001 - best effort
                pass