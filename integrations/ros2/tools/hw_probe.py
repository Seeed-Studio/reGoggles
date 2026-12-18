#!/usr/bin/env python3
"""Hardware probe for the reGoggles SDK (no ROS2 required).

Checks login, sys.info anchor, peripherals, sensor/camera listings, a few
seconds of both IMU live streams, and starting/stopping the built-in camera
RTSP stream. Password comes from REGOGGLES_PW, REGOGGLES_PW_FILE, or
~/.regoggles_pw (never a command-line argument).
"""
from __future__ import annotations

import argparse
import os
import sys
import threading
import time

from regoggles import Client


def password() -> str:
    value = os.environ.get("REGOGGLES_PW")
    if value:
        return value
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
            pass
    raise SystemExit(
        "set REGOGGLES_PW, REGOGGLES_PW_FILE, or ~/.regoggles_pw "
        "(chmod 600) with the device root password"
    )


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="192.168.9.1")
    parser.add_argument("--port", type=int, default=80)
    parser.add_argument("--user", default="root")
    parser.add_argument("--imu-seconds", type=float, default=5.0)
    args = parser.parse_args()

    client = Client(host=args.host, port=args.port, timeout=20.0)
    session = client.login(args.user, password())
    print(f"login: user={session.get('user')} role={session.get('role')} "
          f"must_change={session.get('must_change_password')}")

    info = client.call("regoggles.system", "sys.info", {})
    print(f"sys.info: model={info.get('model')} serial={info.get('serial')} "
          f"fw={info.get('fw_version')} slot={info.get('slot')} "
          f"clock_valid={info.get('clock_valid')}")
    print(f"anchor: {info.get('anchor')}")

    periph = client.call("regoggles.system", "sys.peripherals", {})
    for item in periph.get("peripherals", []):
        print(f"peripheral: {item.get('id'):10s} type={item.get('type'):10s} "
              f"present={item.get('present')}")

    sensors = client.call("regoggles.sensor", "sensor.list", {})
    print(f"sensors: {sensors.get('sensors')}")

    cameras = client.call("regoggles.camera", "camera.list", {})
    for cam in cameras.get("cameras", []):
        print(f"camera: id={cam.get('id')} name={cam.get('name')} "
              f"present={cam.get('present')} modes={cam.get('modes')}")

    counts: dict[int, int] = {}
    events: list[dict] = []

    def pump() -> None:
        try:
            for event in client.events(["imu.samples", "imu.live", "sensor.sync.lost"]):
                events.append(event)
                data = event.get("data") or {}
                if event.get("event") == "imu.samples":
                    iid = int(data.get("id", -1))
                    counts[iid] = counts.get(iid, 0) + int(data.get("count") or 0)
        except Exception as exc:  # noqa: BLE001 - probe keeps going
            print(f"event pump stopped: {exc}")

    thread = threading.Thread(target=pump, daemon=True)
    thread.start()
    time.sleep(0.5)

    started = []
    for iid in (0, 1):
        try:
            result = client.call("regoggles.sensor", "sensor.live.start",
                                 {"id": iid, "odr": 120})
            print(f"imu{iid} live start: {result}")
            started.append(iid)
        except Exception as exc:  # noqa: BLE001
            print(f"imu{iid} live start failed: {exc}")

    time.sleep(max(0.1, args.imu_seconds))
    for iid in started:
        try:
            client.call("regoggles.sensor", "sensor.live.stop", {"id": iid})
        except Exception as exc:  # noqa: BLE001
            print(f"imu{iid} live stop failed: {exc}")
    print(f"imu sample counts over ~{args.imu_seconds:.1f}s: {counts}")
    print(f"events seen: {len(events)}")

    url = ""
    try:
        stream = client.call("regoggles.camera", "camera.stream.start",
                             {"cam": 0, "sinks": ["rtsp"]})
        url = stream.get("url") or ""
        print(f"camera0 stream: {stream}")
    except Exception as exc:  # noqa: BLE001
        print(f"camera0 stream start failed: {exc}")
    finally:
        if url:
            try:
                client.call("regoggles.camera", "camera.stream.stop", {"cam": 0})
                print("camera0 stream stopped")
            except Exception as exc:  # noqa: BLE001
                print(f"camera0 stream stop failed: {exc}")

    try:
        client.call("regoggles.auth", "auth.logout", {"token": session.get("token")})
    except Exception:  # noqa: BLE001
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())