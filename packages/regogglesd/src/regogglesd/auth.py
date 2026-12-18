"""Account system — thin composition over `regoggles.auth` (owned by sysd,
the C service; see packages/sysd/src/auth.c).

Credential verification, session storage, and role policy all live in
sysd — the OpenWrt-native division: the trusted C service owns policy,
this gateway only forwards tokens and maps ubus outcomes onto REST:

    auth.login  -> sysd auth.login      (bad credentials -> 401)
    auth.check  -> sysd auth.check      (unknown token -> 401,
                                         allowed=false -> 403)
    auth.logout -> sysd auth.logout

Tokens ride every API call: `Authorization: Bearer <t>` on REST and the
OTA stream, `?token=` on the two WebSockets (browser WS cannot set
headers). v1 transport is plaintext (USB/NCM physical link =
half-trusted); WiFi requires TLS first — tracked as a hard prerequisite.
"""
from __future__ import annotations

import time

AUTH_OBJECT = "regoggles.auth"
ADMIN_ONLY_ROUTES = ("/v1/term", "/v1/agent/config")

# role checks are policy-free here on purpose: sysd answers them. The
# gateway only pins WHICH routes need which role at the HTTP layer.
_CACHE_TTL_S = 30.0  # auth.check cache per token (logout invalidates it)


class AuthError(Exception):
    def __init__(self, message: str, status: int = 401) -> None:
        self.message = message
        self.status = status
        super().__init__(message)


class Auth:
    """Bearer gate backed by sysd. `gateway` is the daemon's UbusGateway;
    `enabled=False` (--no-auth, tests/bench) passes everything through."""

    def __init__(self, gateway=None, enabled: bool = True) -> None:
        self.gateway = gateway
        self.enabled = enabled
        self._cache: dict[str, tuple[dict, float]] = {}

    def _call(self, method: str, args: dict,
              not_found_status: int = 503) -> dict:
        """One regoggles.auth call; AuthError maps ubus statuses to REST.
        `not_found_status`: NOT_FOUND means "unknown token" on check/
        logout (401) but "regoggles.auth object absent" on login — an
        old sysd without the auth object must fail CLOSED (503)."""
        from .errors import rest_error
        from regoggles.ubus_wire import UbusError

        try:
            return self.gateway.call(AUTH_OBJECT, method, args) or {}
        except UbusError as e:
            name, _http = rest_error(e.status)
            if e.status == 6:  # PERMISSION_DENIED: bad credentials
                raise AuthError("bad credentials") from e
            if e.status == 4:  # NOT_FOUND
                raise AuthError(
                    "not authenticated" if not_found_status == 401
                    else "auth service unavailable",
                    not_found_status) from e
            # anything else (timeout, bus gone): fail closed
            raise AuthError("auth service unavailable", 503) from e

    # ── session lifecycle: login and logout are the auth.login /
    # auth.logout methods through /v1/call like everything else ───
    def forget(self, token: str | None) -> None:
        """Drop the 30 s session cache entry after a logout, so a logged-out
        token stops working at once (the method itself went to sysd)."""
        self._cache.pop(token or "", None)

    # ── enforcement ──────────────────────────────────────────────
    def forget_all(self) -> None:
        """the whole cache is stale (bt.devices.forget dropped every
        paired-device token; a cached verdict would let one through for
        up to _CACHE_TTL_S)"""
        self._cache.clear()

    def check(self, token: str | None, method: str = "*", path: str = "*") -> dict:
        """Authorize one request; returns {user, role}. Raises AuthError.
        `method` is the fully-qualified ubus method when known (the
        /v1/call handler) — sysd applies the viewer read-only policy.
        The 30 s session cache is skipped for viewer method checks: the
        answer depends on the method, not just the token."""
        if not self.enabled:
            return {"user": "-", "role": "admin"}
        if not token:
            raise AuthError("not authenticated")
        cacheable = method == "*"
        if cacheable:
            cached = self._cache.get(token)
            if cached and cached[1] + _CACHE_TTL_S > time.time():
                session = cached[0]
                if path in ADMIN_ONLY_ROUTES and session["role"] != "admin":
                    raise AuthError("admin role required", 403)
                if session.get("must_change_password"):
                    raise AuthError("the default password must be changed first", 403)
                return session
        args: dict = {"token": token}
        if method != "*":
            args["method"] = method
        verdict = self._call("auth.check", args, not_found_status=401)
        session = {"user": verdict.get("user", ""),
                   "role": verdict.get("role", ""),
                   "must_change_password": bool(verdict.get("must_change_password"))}
        if not verdict.get("allowed", False):
            if cacheable:
                self._cache[token] = (session, time.time())
            raise AuthError(f"{session['role']} role is not allowed here", 403)
        if cacheable:
            self._cache[token] = (session, time.time())
        if session["must_change_password"] and cacheable:
            # a byte route (terminal, files, OTA, events): the default
            # password is still in force — only /v1/call lets the change through
            raise AuthError("the default password must be changed first", 403)
        if path in ADMIN_ONLY_ROUTES and session["role"] != "admin":
            raise AuthError("admin role required", 403)
        return session


def token_from_request(headers: dict[str, str], query: dict[str, str]) -> str | None:
    """Bearer header first; `?token=` covers browser WebSocket handshakes
    (the WS API cannot set request headers)."""
    auth_header = headers.get("authorization", "")
    if auth_header.startswith("Bearer "):
        return auth_header[7:].strip()
    return query.get("token")
