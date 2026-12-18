from regoggles.ubus_wire import UbusError

from regoggles_ros2.device import DeviceClient, DeviceConfig, DeviceError


class FakeClient:
    def __init__(self, info=None, login_error=None):
        self.info = info or {"anchor": {"boottime_ns": 1_000, "epoch_ms": 2_000}}
        self.login_error = login_error
        self.calls = []
        self.login_calls = []

    def login(self, user, password):
        self.login_calls.append((user, password))
        if self.login_error is not None:
            raise self.login_error
        return {"token": "T", "role": "admin"}

    def call(self, obj, method, args=None):
        self.calls.append((obj, method, args or {}))
        if method == "sys.info":
            return self.info
        return {"ok": True}

    def download_file(self, session_id, name, dest):
        return 0


def test_connect_login_sync_and_anchor(monkeypatch):
    monkeypatch.setenv("REGOGGLES_PW", "secret")
    fake = FakeClient()
    dev = DeviceClient(DeviceConfig(password_env="REGOGGLES_PW"), client=fake)
    dev.connect()
    assert fake.login_calls == [("root", "secret")]
    assert dev.anchors.require().boottime_ns == 1_000
    methods = [c[1] for c in fake.calls]
    assert "sys.time.set" in methods
    assert "sys.info" in methods
    assert dev.anchors.to_epoch_ns(1_500) == 2_000_000_500


def test_login_error_becomes_device_error(monkeypatch):
    monkeypatch.setenv("REGOGGLES_PW", "secret")
    fake = FakeClient(login_error=UbusError(6, "bad credentials"))
    dev = DeviceClient(DeviceConfig(password_env="REGOGGLES_PW"), client=fake)
    try:
        dev.connect()
    except DeviceError as exc:
        assert exc.status == 6
        assert "bad credentials" in exc.message
    else:
        raise AssertionError("expected DeviceError")


def test_factory_password_gate(monkeypatch):
    monkeypatch.setenv("REGOGGLES_PW", "secret")

    class GateClient(FakeClient):
        def login(self, user, password):
            return {"token": "T", "must_change_password": True}

    dev = DeviceClient(DeviceConfig(password_env="REGOGGLES_PW"), client=GateClient())
    try:
        dev.connect()
    except DeviceError as exc:
        assert "factory password" in exc.message
    else:
        raise AssertionError("expected the factory-password error")


class ExpiringClient(FakeClient):
    """Rejects the first call after ``expire()`` the way the REST gateway
    does for an unknown/expired Bearer token (HTTP 401 -> no ubus status)."""

    def __init__(self):
        super().__init__()
        self.expired = False
        self.tokens = []

    def login(self, user, password):
        self.login_calls.append((user, password))
        token = f"T{len(self.login_calls)}"
        self.tokens.append(token)
        return {"token": token, "role": "admin", "expires_in": 43200}

    def call(self, obj, method, args=None):
        if self.expired and method != "auth.login":
            self.expired = False
            raise UbusError(9, "not authenticated")
        return super().call(obj, method, args)


def test_call_relogins_once_after_expired_token(monkeypatch):
    monkeypatch.setenv("REGOGGLES_PW", "secret")
    fake = ExpiringClient()
    dev = DeviceClient(
        DeviceConfig(password_env="REGOGGLES_PW", relogin_min_interval_s=0.0),
        client=fake,
    )
    dev.connect()
    assert fake.login_calls == [("root", "secret")]

    fake.expired = True
    assert dev.call("regoggles.system", "sys.info") == fake.info
    assert len(fake.login_calls) == 2
    assert fake.tokens[-1] == "T2"


def test_auth_error_without_password_is_flagged(monkeypatch, tmp_path):
    monkeypatch.delenv("REGOGGLES_PW", raising=False)
    monkeypatch.delenv("REGOGGLES_TOKEN", raising=False)
    monkeypatch.delenv("REGOGGLES_PW_FILE", raising=False)
    monkeypatch.setenv("HOME", str(tmp_path))   # no ~/.regoggles_pw fallback
    fake = ExpiringClient()
    dev = DeviceClient(DeviceConfig(password_env="REGOGGLES_PW"), client=fake)
    dev._token = "stale"          # as if $REGOGGLES_TOKEN were set
    fake.expired = True
    try:
        dev.call("regoggles.system", "sys.info")
    except DeviceError as exc:
        assert exc.auth
        assert "REGOGGLES_PW" in exc.message
        assert fake.login_calls == []
    else:
        raise AssertionError("expected an auth DeviceError")


def test_network_error_is_not_auth(monkeypatch):
    monkeypatch.setenv("REGOGGLES_PW", "secret")

    class Flaky(FakeClient):
        def call(self, obj, method, args=None):
            raise ConnectionResetError("boom")

    dev = DeviceClient(DeviceConfig(password_env="REGOGGLES_PW", relogin_min_interval_s=0.0),
                       client=Flaky())
    try:
        dev.call("regoggles.system", "sys.info", retries=0)
    except DeviceError as exc:
        assert not exc.auth
        assert "network" in exc.message
    else:
        raise AssertionError("expected a network DeviceError")

def test_not_found_property_accepts_message_only_envelope():
    assert DeviceError("regoggles.camera", "camera.stream.stop", 4, "x").is_not_found
    assert DeviceError("regoggles.camera", "camera.stream.stop", 9, "not found").is_not_found
    assert not DeviceError("regoggles.camera", "camera.stream.stop", 5, "busy").is_not_found


def test_rest_http_status_flags_auth_and_not_found():
    from regoggles.ubus_wire import RestError
    from regoggles_ros2.device import _is_auth_error

    assert _is_auth_error(RestError(401, 9, "rest error"))
    assert not _is_auth_error(RestError(403, 9, "role denied"))
    assert DeviceError("x", "y", 9, "rest error", http=404).is_not_found
