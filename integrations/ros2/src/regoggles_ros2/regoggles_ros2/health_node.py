"""Publish device health as ``diagnostic_msgs/DiagnosticArray``.

This is the ROS-side view of what the bridge sees: device reachable, clock
valid, both IMUs present, the built-in camera present/streaming, thermal
level, and free storage. It is intentionally a poller (one snapshot every
``health_period_s``), not an event log.
"""
from __future__ import annotations

import rclpy
from diagnostic_msgs.msg import DiagnosticArray, DiagnosticStatus, KeyValue
from .log_compat import CompatNode as Node

from .device import DeviceClient, DeviceConfig, DeviceError


def _kv(key: str, value) -> KeyValue:
    item = KeyValue()
    item.key = key
    item.value = str(value)
    return item


class HealthNode(Node):
    def __init__(self) -> None:
        super().__init__("regoggles_health")

        self.declare_parameter("device_host", "192.168.9.1")
        self.declare_parameter("device_port", 80)
        self.declare_parameter("device_user", "root")
        self.declare_parameter("device_password_env", "REGOGGLES_PW")
        self.declare_parameter("device_token_env", "REGOGGLES_TOKEN")
        self.declare_parameter("device_timeout_s", 20.0)
        self.declare_parameter("resync_period_s", 600.0)
        self.declare_parameter("health_period_s", 5.0)

        self._period = float(self.get_parameter("health_period_s").value)
        self._pub = self.create_publisher(
            DiagnosticArray, "/regoggles/device/health", 10)

        self._dev = DeviceClient(
            DeviceConfig(
                host=str(self.get_parameter("device_host").value),
                port=int(self.get_parameter("device_port").value),
                user=str(self.get_parameter("device_user").value),
                password_env=str(self.get_parameter("device_password_env").value),
                token_env=str(self.get_parameter("device_token_env").value),
                timeout=float(self.get_parameter("device_timeout_s").value),
                resync_period_s=float(self.get_parameter("resync_period_s").value),
            )
        )
        self._dev.connect()
        self.create_timer(self._period, self._tick)
        self.get_logger().info("health node ready (period %.1fs)", self._period)

    def _tick(self) -> None:
        array = DiagnosticArray()
        array.header.stamp = self.get_clock().now().to_msg()
        statuses: list[DiagnosticStatus] = []

        try:
            info = self._dev.call("regoggles.system", "sys.info", {})
            periph = self._dev.call("regoggles.system", "sys.peripherals", {})
            statuses.append(self._device_status(info))
            statuses.extend(self._peripheral_statuses(periph, info))
        except DeviceError as exc:
            status = DiagnosticStatus()
            status.name = "regoggles:device"
            status.level = DiagnosticStatus.ERROR
            status.message = str(exc)
            statuses.append(status)
            info = {}
            periph = {}

        try:
            thermal = self._dev.call("regoggles.system", "sys.thermal", {})
            statuses.append(self._thermal_status(thermal))
        except DeviceError as exc:
            self.get_logger().debug("thermal read failed: %s", exc)

        try:
            storage = self._dev.call("regoggles.files", "files.storage", {})
            statuses.append(self._storage_status(storage))
        except DeviceError as exc:
            self.get_logger().debug("storage read failed: %s", exc)

        try:
            camera = self._dev.call("regoggles.camera", "camera.status", {})
            statuses.append(self._camera_status(camera))
        except DeviceError as exc:
            self.get_logger().debug("camera status failed: %s", exc)

        array.status = statuses
        self._pub.publish(array)

    # ── items ───────────────────────────────────────────────────────────
    def _device_status(self, info: dict) -> DiagnosticStatus:
        status = DiagnosticStatus()
        status.name = "regoggles:device"
        status.hardware_id = str(info.get("serial") or "")
        clock_ok = bool(info.get("clock_valid", False))
        status.level = DiagnosticStatus.OK if clock_ok else DiagnosticStatus.WARN
        status.message = "online" if clock_ok else "online, clock not valid"
        anchor = info.get("anchor") or {}
        status.values = [
            _kv("model", info.get("model", "")),
            _kv("fw_version", info.get("fw_version", "")),
            _kv("slot", info.get("slot", "")),
            _kv("uptime_s", info.get("uptime_s", 0)),
            _kv("clock_valid", clock_ok),
            _kv("anchor_boottime_ns", anchor.get("boottime_ns", 0)),
            _kv("anchor_epoch_ms", anchor.get("epoch_ms", 0)),
        ]
        return status

    def _peripheral_statuses(self, periph: dict, info: dict) -> list[DiagnosticStatus]:
        out: list[DiagnosticStatus] = []
        wanted = {"imu-0", "imu-1", "camera-0", "camera-1", "tof"}
        for item in periph.get("peripherals") or []:
            pid = str(item.get("id") or "")
            if pid not in wanted:
                continue
            status = DiagnosticStatus()
            status.name = f"regoggles:{pid}"
            status.hardware_id = str(info.get("serial") or "")
            present = bool(item.get("present", False))
            # imu1 is expected to be absent when the camera module is unplugged.
            if present:
                status.level = DiagnosticStatus.OK
                status.message = "present"
            elif pid == "imu-1":
                status.level = DiagnosticStatus.WARN
                status.message = "not present (external camera module unplugged?)"
            elif pid == "camera-1":
                status.level = DiagnosticStatus.WARN
                status.message = "not present (external camera not connected)"
            else:
                status.level = DiagnosticStatus.ERROR
                status.message = "not present"
            status.values = [
                _kv("type", item.get("type", "")),
                _kv("present", present),
            ]
            for key in ("fw", "chip_id", "den", "int_en", "state"):
                if key in item:
                    status.values.append(_kv(key, item[key]))
            out.append(status)
        return out

    @staticmethod
    def _thermal_status(thermal: dict) -> DiagnosticStatus:
        status = DiagnosticStatus()
        status.name = "regoggles:thermal"
        level = int(thermal.get("level") or 0)
        status.level = (
            DiagnosticStatus.OK if level <= 1 else
            DiagnosticStatus.WARN if level == 2 else DiagnosticStatus.ERROR
        )
        status.message = f"{thermal.get('name', '')} (level {level})"
        status.values = [
            _kv("level", level),
            _kv("temp_c", thermal.get("temp_c", 0)),
            _kv("enabled", thermal.get("enabled", True)),
        ]
        limits = thermal.get("limits") or {}
        for key, value in limits.items():
            status.values.append(_kv(f"limit_{key}", value))
        return status

    @staticmethod
    def _storage_status(storage: dict) -> DiagnosticStatus:
        status = DiagnosticStatus()
        status.name = "regoggles:storage"
        free_mb = float(storage.get("free_mb") or 0)
        status.level = (
            DiagnosticStatus.OK if free_mb > 500 else
            DiagnosticStatus.WARN if free_mb > 64 else DiagnosticStatus.ERROR
        )
        status.message = f"{free_mb:.0f} MB free"
        status.values = [
            _kv("free_mb", free_mb),
            _kv("reserve_mb", storage.get("reserve_mb", 0)),
        ]
        return status

    @staticmethod
    def _camera_status(camera: dict) -> DiagnosticStatus:
        status = DiagnosticStatus()
        status.name = "regoggles:camera"
        cams = camera.get("cams") or []
        active = [c for c in cams if c.get("active")]
        status.level = DiagnosticStatus.OK
        status.message = (
            "streaming: " + ",".join(str(c.get("id")) for c in active)
            if active else "idle"
        )
        status.values = [
            _kv(f"cam{c.get('id')}_active", c.get("active", False))
            for c in cams
        ]
        return status

    def destroy_node(self) -> bool:
        self._dev.close()
        return super().destroy_node()


def main(args=None) -> None:
    rclpy.init(args=args)
    node = None
    try:
        node = HealthNode()
        rclpy.spin(node)
    except KeyboardInterrupt:
        pass
    except Exception as exc:  # noqa: BLE001
        if node is not None:
            node.get_logger().fatal(f"health node failed: {exc}")
        else:
            print(f"regoggles_health failed: {exc}")
        raise
    finally:
        if node is not None:
            node.destroy_node()
        rclpy.shutdown()


if __name__ == "__main__":
    main()