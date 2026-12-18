"""Publish both reGoggles IMUs as ``sensor_msgs/Imu``.

Data path: ``sensor.live.start {id, odr}`` on the device, then the
``imu.samples`` WebSocket event. Every sample carries the device boottime in
nanoseconds; it is converted to an epoch stamp with the anchor from
``sys.info``. Units: the device reports g and deg/s, ROS wants m/s^2 and rad/s.
"""
from __future__ import annotations

import math
import threading
import time

import rclpy
from .log_compat import CompatNode as Node
from rclpy.qos import (
    DurabilityPolicy,
    HistoryPolicy,
    QoSProfile,
    ReliabilityPolicy,
)
from sensor_msgs.msg import Imu

from .device import DeviceClient, DeviceConfig, DeviceError

GRAVITY = 9.80665
DEG2RAD = math.pi / 180.0


class ImuNode(Node):
    def __init__(self) -> None:
        super().__init__("regoggles_imu")

        self.declare_parameter("device_host", "192.168.9.1")
        self.declare_parameter("device_port", 80)
        self.declare_parameter("device_user", "root")
        self.declare_parameter("device_password_env", "REGOGGLES_PW")
        self.declare_parameter("device_token_env", "REGOGGLES_TOKEN")
        self.declare_parameter("device_timeout_s", 20.0)
        self.declare_parameter("resync_period_s", 600.0)
        self.declare_parameter("imu_ids", [0, 1])
        self.declare_parameter("imu_odr", 120)
        self.declare_parameter("strict_imu", False)
        self.declare_parameter("imu_fallback_after_s", 3.0)
        self.declare_parameter("imu_poll_hz", 50.0)
        self.declare_parameter("imu_poll_ids", "")
        self.declare_parameter("frame_prefix", "regoggles")
        self.declare_parameter("accel_covariance", 1.0e-3)
        self.declare_parameter("gyro_covariance", 1.0e-5)

        self._ids = [int(v) for v in self.get_parameter("imu_ids").value]
        self._odr = int(self.get_parameter("imu_odr").value)
        self._strict = bool(self.get_parameter("strict_imu").value)
        self._fallback_after = float(self.get_parameter("imu_fallback_after_s").value)
        self._poll_hz = float(self.get_parameter("imu_poll_hz").value)
        self._force_poll = {
            int(v) for v in str(self.get_parameter("imu_poll_ids").value).split(",")
            if v.strip()
        }
        self._prefix = str(self.get_parameter("frame_prefix").value)
        self._accel_cov = float(self.get_parameter("accel_covariance").value)
        self._gyro_cov = float(self.get_parameter("gyro_covariance").value)

        qos = QoSProfile(
            history=HistoryPolicy.KEEP_LAST,
            depth=200,
            reliability=ReliabilityPolicy.BEST_EFFORT,
            durability=DurabilityPolicy.VOLATILE,
        )
        self._pubs = {
            iid: self.create_publisher(Imu, f"/regoggles/imu{iid}/data_raw", qos)
            for iid in self._ids
        }
        self._counts = {iid: 0 for iid in self._ids}
        self._last_sample = {iid: 0.0 for iid in self._ids}
        self._live_started_at = {}
        self._fallback = {}
        self._fallback_threads = []
        self._sync_lost_last = {}
        self._sync_lost_count = {}
        self._t0 = time.time()
        self._last_stat = self._t0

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
        self.get_logger().info(
            "device %s connected; anchor boottime=%s epoch_ms=%s",
            self._dev.config.host,
            self._dev.anchors.require().boottime_ns,
            self._dev.anchors.require().epoch_ms,
        )

        for iid in self._ids:
            if iid in self._force_poll:
                self._start_poll(iid, "configured imu_poll_ids")
                continue
            try:
                result = self._dev.call(
                    "regoggles.sensor", "sensor.live.start",
                    {"id": iid, "odr": self._odr},
                )
                self._live_started_at[iid] = time.time()
                self.get_logger().info("imu%d live stream: %s", iid, result)
            except DeviceError as exc:
                if self._strict:
                    raise
                self.get_logger().warning(
                    "imu%d live stream failed (%s); continuing with the others",
                    iid, exc,
                )

        self._dev.start_events(
            ["imu.samples", "imu.live", "sensor.sync.lost"],
            self._on_event,
            name="regoggles-imu-events",
        )

        period = float(self.get_parameter("resync_period_s").value)
        if period > 0:
            self.create_timer(period, self._refresh_anchor)
        self.create_timer(1.0, self._check_fallbacks)
        self.create_timer(10.0, self._log_stats)

    # ── events ──────────────────────────────────────────────────────────
    def _on_event(self, event: dict) -> None:
        name = event.get("event")
        data = event.get("data") or {}
        if name == "imu.samples":
            self._on_samples(data)
        elif name == "imu.live":
            self.get_logger().info(
                "imu.live on=%s id=%s error=%s",
                data.get("on"), data.get("id"), data.get("error"),
            )
        elif name == "sensor.sync.lost":
            iid = data.get("id", -1)
            now = time.time()
            last = self._sync_lost_last.get(iid, 0.0)
            self._sync_lost_count[iid] = self._sync_lost_count.get(iid, 0) + 1
            if now - last >= 10.0:
                self.get_logger().warning(
                    "imu%s stream lost samples: %s (%d times in the last %.0fs)",
                    iid, data.get("reason"), self._sync_lost_count[iid], now - last,
                )
                self._sync_lost_last[iid] = now
                self._sync_lost_count[iid] = 0

    def _on_samples(self, data: dict) -> None:
        try:
            iid = int(data.get("id", -1))
        except (TypeError, ValueError):
            return
        if iid not in self._pubs:
            return
        self._last_sample[iid] = time.time()
        for row in data.get("samples") or []:
            if len(row) < 7:
                continue
            try:
                ts_ns = int(row[0])
                ax, ay, az, gx, gy, gz = (float(v) for v in row[1:7])
            except (TypeError, ValueError):
                continue
            self._publish_sample(iid, ax, ay, az, gx, gy, gz, ts_ns)

    def _publish_sample(self, iid: int, ax: float, ay: float, az: float,
                        gx: float, gy: float, gz: float, ts_ns: int) -> None:
        pub = self._pubs.get(iid)
        if pub is None:
            return
        anchor = self._dev.anchors.get()
        if anchor is None:
            self.get_logger().warning("no time anchor yet; dropping imu%d samples", iid)
            return
        frame_id = f"{self._prefix}_imu{iid}_link"
        msg = Imu()
        stamp_ns = anchor.to_epoch_ns(ts_ns)
        msg.header.stamp.sec = stamp_ns // 1_000_000_000
        msg.header.stamp.nanosec = stamp_ns % 1_000_000_000
        msg.header.frame_id = frame_id
        msg.linear_acceleration.x = ax * GRAVITY
        msg.linear_acceleration.y = ay * GRAVITY
        msg.linear_acceleration.z = az * GRAVITY
        msg.angular_velocity.x = gx * DEG2RAD
        msg.angular_velocity.y = gy * DEG2RAD
        msg.angular_velocity.z = gz * DEG2RAD
        msg.orientation.w = 1.0
        msg.orientation_covariance[0] = -1.0
        for i in (0, 4, 8):
            msg.linear_acceleration_covariance[i] = self._accel_cov
            msg.angular_velocity_covariance[i] = self._gyro_cov
        pub.publish(msg)
        self._counts[iid] += 1

    # ── fallback: the module IMU's INT1 may not reach the SoC ───────────
    def _check_fallbacks(self) -> None:
        now = time.time()
        for iid in self._ids:
            if iid in self._fallback:
                continue
            started = self._live_started_at.get(iid)
            if not started or self._last_sample[iid] != 0.0:
                continue
            if now - started < self._fallback_after:
                continue
            self.get_logger().warning(
                "imu%d live stream has produced no samples for %.1fs; "
                "the INT1 line is probably not reaching the SoC. Switching this "
                "IMU to I2C point-read polling at %.0f Hz (coarser timing).",
                iid, now - started, self._poll_hz,
            )
            try:
                self._dev.call("regoggles.sensor", "sensor.live.stop", {"id": iid})
            except Exception:  # noqa: BLE001 - the lease may already be gone
                pass
            self._start_poll(iid, "live stream starved")

    def _start_poll(self, iid: int, reason: str) -> None:
        if iid in self._fallback:
            return
        stop = threading.Event()
        self._fallback[iid] = stop
        self._last_sample[iid] = time.time()
        thread = threading.Thread(
            target=self._poll_loop, args=(iid, stop), daemon=True,
            name=f"regoggles-imu{iid}-poll",
        )
        self._fallback_threads.append(thread)
        thread.start()
        self.get_logger().warning(
            "imu%d is published from point reads (%s); timestamps are read-time, "
            "not hardware DRDY timestamps", iid, reason,
        )

    def _poll_loop(self, iid: int, stop: threading.Event) -> None:
        period = 1.0 / max(self._poll_hz, 1.0)
        while not stop.is_set() and rclpy.ok():
            t0 = time.monotonic()
            try:
                result = self._dev.call(
                    "regoggles.sensor", "sensor.imu.read", {"id": iid}, retries=1)
                ts_ns = int(result.get("ts_ns") or 0)
                if not ts_ns:
                    raise ValueError("sensor.imu.read returned no ts_ns")
                self._publish_sample(
                    iid,
                    float(result["ax"]), float(result["ay"]), float(result["az"]),
                    float(result["gx"]), float(result["gy"]), float(result["gz"]),
                    ts_ns,
                )
                self._last_sample[iid] = time.time()
            except (DeviceError, KeyError, TypeError, ValueError) as exc:
                self.get_logger().warning("imu%d point read failed: %s", iid, exc)
                stop.wait(1.0)
                continue
            elapsed = time.monotonic() - t0
            if elapsed < period:
                stop.wait(period - elapsed)

    # ── housekeeping ────────────────────────────────────────────────────
    def _refresh_anchor(self) -> None:
        try:
            anchor = self._dev.refresh_anchor()
            self.get_logger().debug(
                "anchor refreshed boottime=%s epoch_ms=%s",
                anchor.boottime_ns, anchor.epoch_ms,
            )
        except Exception as exc:  # noqa: BLE001
            self.get_logger().warning("anchor refresh failed: %s", exc)

    def _log_stats(self) -> None:
        now = time.time()
        dt = max(now - self._last_stat, 1e-6)
        rates = {iid: self._counts[iid] / dt for iid in self._ids}
        self._counts = {iid: 0 for iid in self._ids}
        self._last_stat = now
        self.get_logger().info(
            "imu rates: " + ", ".join(f"imu{iid}={rate:.0f}Hz" for iid, rate in rates.items())
            + "; poll fallback: " + (",".join(str(i) for i in sorted(self._fallback)) or "none")
        )

    def destroy_node(self) -> bool:
        for stop in self._fallback.values():
            stop.set()
        for thread in self._fallback_threads:
            thread.join(timeout=2.0)
        for iid in self._ids:
            try:
                self._dev.call("regoggles.sensor", "sensor.live.stop", {"id": iid})
            except Exception:  # noqa: BLE001 - best effort
                pass
        self._dev.close()
        return super().destroy_node()


def main(args=None) -> None:
    rclpy.init(args=args)
    node = None
    try:
        node = ImuNode()
        rclpy.spin(node)
    except KeyboardInterrupt:
        pass
    except Exception as exc:  # noqa: BLE001
        if node is not None:
            node.get_logger().fatal(f"imu node failed: {exc}")
        else:
            print(f"regoggles_imu failed: {exc}")
        raise
    finally:
        if node is not None:
            node.destroy_node()
        rclpy.shutdown()


if __name__ == "__main__":
    main()