"""Capability manifest — the api.manifest method: what this device is and
what it can do, as built.

Live where the bus can answer (identity and version from sys.info, the time
anchor, sync and calibration state, the API surface); static where it is a
property of this firmware (transports, stream formats). Every live probe
degrades — an absent or wedged service yields a neutral value, never a 500:
the manifest is how a client discovers a half-booted device, so it must
describe reality, not fail on it.

schema_version versions this document's shape; api_version versions the
method surface in `api` (the conventions: parameters and reply fields are
only ever added inside one api_version).
"""
from __future__ import annotations

from typing import Any

from regoggles.ubus_wire import UbusError

SCHEMA_VERSION = 2
API_VERSION = 1

# capability -> the object that provides it (gateway-owned ones are always there)
_CAPS = (("camera", "regoggles.camera"), ("imu", "regoggles.sensor"),
         ("audio", "regoggles.audio"), ("input", "regoggles.input"),
         ("wifi", "regoggles.network.wifi"), ("bluetooth", "regoggles.bt"),
         ("ota", "regoggles.ota"), ("capture", "regoggles.capture"),
         ("files", "regoggles.files"), ("log", "regoggles.log"))
_LOCAL_OBJECTS = ("regoggles.api", "regoggles.capture", "regoggles.files", "regoggles.log")

_TRANSPORTS = {
    "http": {"control": "/v1/call", "events": "/v1/events"},
    "ble": {"service": "0xff11", "write": "0xff13", "notify": "0xff12",
            "control": "the /v1/call envelope as one JSON line per write",
            "events": "bt.events {on, filter} -> {\"event\",\"data\"} lines, "
                      "fragmented as {\"eid\",\"seq\",\"total\",\"d\"}",
            "download": False, "upload": False},
}


def build_manifest(gateway, http_port: int | None = None) -> dict:
    """Assemble the manifest from the live bus (never raises)."""
    present = _present_objects(gateway)
    info = _safe_call(gateway, "regoggles.system", "sys.info", present) or {}
    sync = _safe_call(gateway, "regoggles.sensor", "sensor.sync.status", present) or {}
    calib = _safe_call(gateway, "regoggles.sensor", "sensor.calib.status", present,
                       {"id": 0}) or {}
    available = present | set(_LOCAL_OBJECTS)

    device = {"model": info.get("model", "reGoggles"),
              "serial": info.get("serial", ""),
              "fw_version": info.get("fw_version", "")}
    for src, dst in (("git_branch", "git_branch"), ("build_date", "build_date"),
                     ("slot", "slot")):
        if info.get(src):
            device[dst] = info[src]

    streams: dict[str, Any] = {}
    if "regoggles.camera" in available:
        streams["camera"] = {"codec": "h264", "lan": "rtsp", "browser": "webrtc"}
    if "regoggles.sensor" in available:
        streams["imu"] = {"units": {"accel": "g", "gyro": "dps"},
                          "live": "imu.samples on /v1/events", "file": "rgimu1"}
    if "regoggles.audio" in available:
        streams["audio"] = {"rate_hz": 16000, "file": ["aac-in-mp4", "wav-4ch"]}
    if "regoggles.tof" in available:
        streams["tof"] = {"zones": [54, 42], "unit": "mm",
                          "latest": "/v1/tof/frame.bin", "live": "tof.samples on /v1/events",
                          "file": "rgtof1"}

    transports = {k: dict(v) for k, v in _TRANSPORTS.items()}
    if http_port:
        transports["http"]["port"] = http_port

    return {
        "schema_version": SCHEMA_VERSION,
        "api_version": API_VERSION,
        "device": device,
        "capabilities": [c for c, o in _CAPS if o in available],
        "time": {"clock": "boottime", "valid": bool(info.get("clock_valid")),
                 "anchor": info.get("anchor") or {}},
        "transports": transports,
        "streams": streams,
        "sync": {"camera_imu": "den", "imus": sync.get("imus", [])},
        "calibration": {"imu0": {k: calib.get(k, "") for k in ("state", "rig_id", "date")}},
        # the live API surface: every object with its methods and their
        # argument types (daemon objects from the bus, gateway-owned ones
        # included)
        "api": {"version": API_VERSION, "objects": _api_surface(gateway)},
    }


def _api_surface(gateway) -> dict:
    signatures = getattr(gateway, "signatures", None)
    if not callable(signatures):
        return {}
    try:
        return signatures()
    except Exception:
        return {}


def _present_objects(gateway) -> set[str]:
    try:
        return {o for o in gateway.objects() if o.startswith("regoggles.")}
    except UbusError:
        return set()


def _safe_call(gateway, obj: str, method: str, present: set[str],
               args: dict | None = None) -> dict | None:
    if obj not in present:
        return None
    try:
        return gateway.call(obj, method, args or {})
    except UbusError:
        return None
