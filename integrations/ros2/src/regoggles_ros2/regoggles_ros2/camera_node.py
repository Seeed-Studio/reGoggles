"""Publish the reGoggles cameras as ROS image topics.

Device side: one ``camera.stream.start`` for all requested cameras (the
camera daemon runs them in one media process), RTSP sinks. Host side:
one GStreamer pipeline per camera, decoded and republished as
``sensor_msgs/Image`` / ``CompressedImage`` + ``CameraInfo``.

Default configuration enables both cameras:
- cam0: built-in, right side of the glasses
- cam1: external module, left side (hot-pluggable)

Time: RTSP frames carry a stream-relative PTS. The first frame per camera is
paired with the device boottime estimated from ``sys.info``; later frames use
that offset. This is a live approximation. ``camera_time_source=arrival``
stamps at host arrival instead. The exact path is a recorded session.
"""
from __future__ import annotations

import os
import socket
import threading
import time
from dataclasses import dataclass, field
from typing import Optional
from urllib.parse import urlparse

# GStreamer must be imported BEFORE OpenCV/cv_bridge on this image: loading
# cv2 first and then gi/Gst segfaults rclpy.Node creation (reproduced with a
# minimal Node; the reverse order is stable).
try:
    import gi

    gi.require_version("Gst", "1.0")
    from gi.repository import Gst, GLib

    Gst.init(None)
    _GST_IMPORT_ERROR = None
except Exception as exc:  # noqa: BLE001 - reported by the node at startup
    Gst = None  # type: ignore[assignment]
    GLib = None  # type: ignore[assignment]
    _GST_IMPORT_ERROR = exc

import json

import cv2
import numpy as np
import rclpy
from cv_bridge import CvBridge
from rclpy.qos import (
    DurabilityPolicy,
    HistoryPolicy,
    QoSProfile,
    ReliabilityPolicy,
)
from sensor_msgs.msg import CameraInfo, CompressedImage, Image
from std_msgs.msg import String

from .device import DeviceClient, DeviceConfig, DeviceError
from .log_compat import CompatNode as Node
from .time_sync import OffsetTimeMapper


@dataclass
class CameraState:
    cam_id: int
    frame_id: str
    url: str = ""
    pipeline: object = None
    appsink: object = None
    bus: object = None
    running: bool = False
    last_frame: float = 0.0
    frames: int = 0
    mapper: OffsetTimeMapper = field(default_factory=OffsetTimeMapper)


class CameraNode(Node):
    def __init__(self) -> None:
        super().__init__("regoggles_camera")

        self.declare_parameter("device_host", "192.168.9.1")
        self.declare_parameter("device_port", 80)
        self.declare_parameter("device_user", "root")
        self.declare_parameter("device_password_env", "REGOGGLES_PW")
        self.declare_parameter("device_token_env", "REGOGGLES_TOKEN")
        self.declare_parameter("device_timeout_s", 20.0)
        self.declare_parameter("resync_period_s", 600.0)
        self.declare_parameter("camera_ids", [0, 1])
        self.declare_parameter("camera_width", 1280)
        self.declare_parameter("camera_height", 720)
        self.declare_parameter("camera_fps", 30)
        self.declare_parameter("camera_bitrate", 4000000)
        self.declare_parameter("camera_publish_raw", False)
        self.declare_parameter("camera_publish_compressed", True)
        self.declare_parameter("camera_jpeg_quality", 85)
        self.declare_parameter("camera_info_url", "")
        self.declare_parameter("camera_info_url_cam1", "")
        self.declare_parameter("camera_time_source", "rtsp_pts")
        self.declare_parameter("camera_rtsp_protocols", "udp")
        self.declare_parameter("camera_rtsp_latency_ms", 200)
        self.declare_parameter("camera_restart_backoff_s", 1.0)
        self.declare_parameter("camera_stream_control_topic",
                               "/regoggles/camera/stream_control")
        self.declare_parameter("camera_watchdog_s", 10.0)
        self.declare_parameter("frame_prefix", "regoggles")

        ids = [int(v) for v in self.get_parameter("camera_ids").value]
        self._ids = sorted(set(ids)) or [0]
        self._width = int(self.get_parameter("camera_width").value)
        self._height = int(self.get_parameter("camera_height").value)
        self._fps = int(self.get_parameter("camera_fps").value)
        self._bitrate = int(self.get_parameter("camera_bitrate").value)
        self._publish_raw = bool(self.get_parameter("camera_publish_raw").value)
        self._publish_compressed = bool(self.get_parameter("camera_publish_compressed").value)
        self._jpeg_quality = int(self.get_parameter("camera_jpeg_quality").value)
        self._time_source = str(self.get_parameter("camera_time_source").value)
        self._protocols = str(self.get_parameter("camera_rtsp_protocols").value)
        self._rtsp_latency = int(self.get_parameter("camera_rtsp_latency_ms").value)
        self._restart_backoff = float(self.get_parameter("camera_restart_backoff_s").value)
        self._watchdog_s = float(self.get_parameter("camera_watchdog_s").value)
        self._prefix = str(self.get_parameter("frame_prefix").value)
        self._stream_wanted = {cam_id: True for cam_id in self._ids}
        self._restart_delay = self._restart_backoff
        self._thermal_pause_until = 0.0
        self._thermal_retry_started = False

        if _GST_IMPORT_ERROR is not None:
            raise RuntimeError(
                "GStreamer Python bindings are missing: install python3-gi and "
                f"gstreamer1.0-* ({_GST_IMPORT_ERROR})"
            )

        self._bridge = CvBridge()
        qos_image = QoSProfile(
            history=HistoryPolicy.KEEP_LAST,
            depth=5,
            reliability=ReliabilityPolicy.BEST_EFFORT,
            durability=DurabilityPolicy.VOLATILE,
        )
        qos_info = QoSProfile(
            history=HistoryPolicy.KEEP_LAST,
            depth=5,
            reliability=ReliabilityPolicy.RELIABLE,
            durability=DurabilityPolicy.VOLATILE,
        )
        self._states: dict[int, CameraState] = {}
        self._pub_raw = {}
        self._pub_comp = {}
        self._pub_info = {}
        for cam_id in self._ids:
            self._states[cam_id] = CameraState(
                cam_id=cam_id,
                frame_id=f"{self._prefix}_cam{cam_id}_optical_frame",
            )
            self._pub_raw[cam_id] = self.create_publisher(
                Image, f"/regoggles/cam{cam_id}/image_raw", qos_image)
            self._pub_comp[cam_id] = self.create_publisher(
                CompressedImage, f"/regoggles/cam{cam_id}/image_compressed", qos_image)
            self._pub_info[cam_id] = self.create_publisher(
                CameraInfo, f"/regoggles/cam{cam_id}/camera_info", qos_info)

        self._calib = {
            0: self._load_camera_info(str(self.get_parameter("camera_info_url").value)),
            1: self._load_camera_info(str(self.get_parameter("camera_info_url_cam1").value)),
        }
        self._lock = threading.RLock()
        self._stopping = False
        self._restart_scheduled = False
        self._ready = False
        self._control_state_seen = False
        self._target_ids: list[int] = []
        self._last_presence_check = 0.0

        # rtspsrc/RTCP and the bus watch need a running GLib main context.
        # The ROS executor does not iterate it, so run one on a daemon thread.
        self._glib_loop = GLib.MainLoop()
        self._glib_thread = threading.Thread(
            target=self._glib_loop.run, daemon=True, name="regoggles-glib")
        self._glib_thread.start()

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
        # The control node retains the full per-camera state. Subscribe and
        # drain it before starting anything: a stream stopped on purpose must
        # stay stopped after this node restarts.
        qos_control = QoSProfile(
            history=HistoryPolicy.KEEP_LAST,
            depth=1,
            reliability=ReliabilityPolicy.RELIABLE,
            durability=DurabilityPolicy.TRANSIENT_LOCAL,
        )
        control_topic = str(self.get_parameter("camera_stream_control_topic").value)
        self.create_subscription(
            String, control_topic, self._on_stream_control, qos_control)
        # A volatile subscription keeps plain CLI publishers working; the
        # retained one above is what restores state after a restart.  A
        # retained publisher matches both, and the handler is idempotent.
        self.create_subscription(
            String, control_topic, self._on_stream_control, 10)
        try:
            deadline = time.monotonic() + 0.5
            while not self._control_state_seen and time.monotonic() < deadline:
                rclpy.spin_once(self, timeout_sec=0.1)
        except Exception as exc:  # noqa: BLE001 - startup must not depend on it
            self.get_logger().warning(
                "initial stream-control sync skipped: %s", exc)
        targets = self._start_device_stream()
        self._start_pipelines(targets)
        self._ready = True
        self._dev.start_events(
            ["camera.stream.down", "camera.state"],
            self._on_device_event,
            name="regoggles-camera-events",
        )
        self.create_timer(2.0, self._watchdog)
        self.create_timer(600.0, self._refresh_anchor)
        self.get_logger().info(
            "camera node ready: %s",
            ", ".join(f"cam{i}" for i in targets) or "idle (no camera streaming)")

    # ── device stream ───────────────────────────────────────────────────
    def _present_ids(self) -> set[int]:
        listing = self._dev.call("regoggles.camera", "camera.list", {})
        return {
            int(cam.get("id", -1))
            for cam in listing.get("cameras", [])
            if cam.get("present")
        }

    def _refresh_status(self) -> dict:
        status = self._dev.call("regoggles.camera", "camera.status", {})
        for cam in status.get("cams", []):
            try:
                cam_id = int(cam.get("id", -1))
            except (TypeError, ValueError):
                continue
            state = self._states.get(cam_id)
            if state is None:
                continue
            url = cam.get("url")
            if url:
                state.url = str(url).replace("<device>", self._dev.config.host)
            state.frames = int(cam.get("frames") or 0)
        return status

    def _start_device_stream(self) -> list[int]:
        present = self._present_ids()
        targets = [cam_id for cam_id in self._ids
                   if cam_id in present and self._stream_wanted.get(cam_id, True)]
        if not targets:
            if not any(self._stream_wanted.get(i, True) for i in self._ids):
                # Every camera was stopped on purpose; a restarted camera node
                # must come up idle instead of failing or reopening streams.
                self.get_logger().info("all requested cameras are stopped")
            else:
                # Wanted cameras are absent (hot-pluggable cam1) or the ones
                # present were stopped.  Come up idle and let the watchdog
                # start them when the wanted set and presence line up.
                self.get_logger().warning(
                    "no wanted camera is present yet (%s); idling until it "
                    "appears", self._ids)
            self._target_ids = []
            return []
        self._target_ids = targets
        if targets != self._ids:
            self.get_logger().warning(
                "requested cameras %s, present now: %s", self._ids, targets)

        modes = {}
        for cam in self._dev.call("regoggles.camera", "camera.list", {}).get("cameras", []):
            if int(cam.get("id", -1)) in targets:
                modes[int(cam["id"])] = cam.get("modes") or []
        if any(modes.values()) and (self._width or self._height or self._fps):
            if not all(self._mode_available(modes.get(cam_id, [])) for cam_id in targets):
                self.get_logger().warning(
                    "requested %dx%d@%d is not available on all cameras; "
                    "using each camera's default mode",
                    self._width, self._height, self._fps)
                self._width = self._height = self._fps = 0

        args: dict = {"cams": targets, "sinks": ["rtsp"]}
        main = {}
        if self._width:
            main["w"] = self._width
        if self._height:
            main["h"] = self._height
        if self._fps:
            main["fps"] = self._fps
        if self._bitrate:
            main["bitrate"] = self._bitrate
        if main:
            args["main"] = main
        result = self._dev.call("regoggles.camera", "camera.stream.start", args)
        self._refresh_status()
        fallback_host = self._dev.config.host
        fallback_url = str(result.get("url") or "")
        for cam_id in targets:
            state = self._states[cam_id]
            if not state.url:
                if fallback_url:
                    state.url = fallback_url.replace(
                        f"/ch{targets[0]}", f"/ch{cam_id}")
                else:
                    state.url = f"rtsp://{fallback_host}:8555/ch{cam_id}"
                self.get_logger().warning(
                    "cam%d has no status URL; using %s", cam_id, state.url)
            if not self._wait_rtsp_ready(state.url):
                self.get_logger().warning(
                    "RTSP server %s did not answer OPTIONS yet", state.url)
        return targets

    def _mode_available(self, modes: list) -> bool:
        if not modes:
            return True
        return any(
            int(m.get("w", 0)) == self._width
            and int(m.get("h", 0)) == self._height
            and int(m.get("fps", 0)) >= self._fps
            for m in modes
        )

    def _wait_rtsp_ready(self, url: str, timeout: float = 10.0) -> bool:
        parsed = urlparse(url)
        host = parsed.hostname or self._dev.config.host
        port = parsed.port or 8555
        path = parsed.path or "/ch0"
        deadline = time.time() + timeout
        while time.time() < deadline and not self._stopping:
            try:
                with socket.create_connection((host, port), timeout=1.0) as sock:
                    options = (
                        f"OPTIONS rtsp://{host}:{port}{path} RTSP/1.0\r\n"
                        "CSeq: 1\r\nUser-Agent: regoggles_ros2\r\n\r\n"
                    )
                    sock.sendall(options.encode())
                    if not sock.recv(2048).decode(errors="replace").startswith("RTSP/1.0 200"):
                        raise OSError("OPTIONS not ready")
                    describe = (
                        f"DESCRIBE rtsp://{host}:{port}{path} RTSP/1.0\r\n"
                        "CSeq: 2\r\nAccept: application/sdp\r\n"
                        "User-Agent: regoggles_ros2\r\n\r\n"
                    )
                    sock.sendall(describe.encode())
                    if sock.recv(4096).decode(errors="replace").startswith("RTSP/1.0 200"):
                        return True
            except OSError:
                pass
            time.sleep(0.3)
        return False

    def _device_streams_active(self, targets: list[int]) -> bool:
        try:
            status = self._refresh_status()
        except DeviceError:
            return False
        active = {
            int(cam.get("id", -1))
            for cam in status.get("cams", [])
            if cam.get("active")
        }
        return all(cam_id in active for cam_id in targets)

    def _stop_device_stream(self) -> None:
        try:
            self._dev.call("regoggles.camera", "camera.stream.stop", {})
        except DeviceError as exc:
            if not exc.is_not_found:   # already stopped is the normal teardown case
                self.get_logger().warning("camera.stream.stop failed: %s", exc)
        except Exception as exc:  # noqa: BLE001 - best effort
            self.get_logger().warning("camera.stream.stop failed: %s", exc)

    # ── GStreamer ───────────────────────────────────────────────────────
    def _start_pipelines(self, targets: list[int]) -> None:
        with self._lock:
            self._stop_all_pipelines_locked()
            for index, cam_id in enumerate(targets):
                self._start_pipeline_locked(self._states[cam_id])
                if index + 1 < len(targets):
                    # The media process registers the second RTSP path a
                    # moment after the first; a short stagger avoids a 404.
                    time.sleep(0.5)

    def _start_pipeline_locked(self, state: CameraState) -> None:
        if not state.url:
            self.get_logger().warning("cam%d has no RTSP URL; not starting", state.cam_id)
            return
        pipeline_str = (
            f"rtspsrc location={state.url} latency={self._rtsp_latency} "
            f"protocols={self._protocols} "
            "! rtph264depay ! h264parse ! avdec_h264 "
            "! videoconvert ! video/x-raw,format=BGR "
            f"! appsink name=sink{state.cam_id} emit-signals=true sync=false "
            "max-buffers=2 drop=true"
        )
        pipeline = Gst.parse_launch(pipeline_str)
        # A restarted RTSP pipeline starts its PTS over; the old offset
        # pairs would mix two stream epochs and skew every timestamp.
        state.mapper.reset()
        appsink = pipeline.get_by_name(f"sink{state.cam_id}")
        appsink.connect("new-sample", self._on_sample, state.cam_id)
        bus = pipeline.get_bus()
        bus.add_signal_watch()
        bus.connect("message::error", self._on_bus_error, state.cam_id)
        bus.connect("message::eos", self._on_bus_eos, state.cam_id)
        pipeline.set_state(Gst.State.PLAYING)
        state.pipeline = pipeline
        state.appsink = appsink
        state.bus = bus
        state.running = True
        state.last_frame = time.time()
        self.get_logger().info("cam%d GStreamer pipeline started (%s)",
                               state.cam_id, state.url)

    def _stop_pipeline_locked(self, state: CameraState) -> None:
        if state.pipeline is not None:
            try:
                state.pipeline.set_state(Gst.State.NULL)
            except Exception:  # noqa: BLE001
                pass
            state.pipeline = None
            state.appsink = None
            state.bus = None
        state.running = False

    def _stop_all_pipelines_locked(self) -> None:
        for state in self._states.values():
            self._stop_pipeline_locked(state)

    def _on_bus_error(self, bus, message, cam_id: int) -> None:
        err, debug = message.parse_error()
        self.get_logger().error("cam%d GStreamer error: %s (%s)", cam_id, err, debug)
        self._schedule_restart(f"cam{cam_id} gstreamer error")

    def _on_bus_eos(self, bus, message, cam_id: int) -> None:
        self.get_logger().warning("cam%d GStreamer EOS", cam_id)
        self._schedule_restart(f"cam{cam_id} gstreamer eos")

    # ── frames ──────────────────────────────────────────────────────────
    def _on_sample(self, appsink, cam_id: int):
        state = self._states.get(cam_id)
        if state is None:
            return Gst.FlowReturn.OK
        try:
            sample = appsink.emit("pull-sample")
            if sample is None:
                return Gst.FlowReturn.OK
            buf = sample.get_buffer()
            caps = sample.get_caps().get_structure(0)
            width = int(caps.get_value("width"))
            height = int(caps.get_value("height"))
            ok, mapinfo = buf.map(Gst.MapFlags.READ)
            if not ok:
                return Gst.FlowReturn.OK
            try:
                frame = np.ndarray((height, width, 3), dtype=np.uint8,
                                   buffer=mapinfo.data).copy()
            finally:
                buf.unmap(mapinfo)
            stamp_ns = self._stamp_ns(state, buf)
            self._publish(state, frame, width, height, stamp_ns)
            state.last_frame = time.time()
            state.frames += 1
        except Exception as exc:  # noqa: BLE001 - never kill the streaming thread
            self.get_logger().error("cam%d frame handling failed: %s", cam_id, exc)
        return Gst.FlowReturn.OK

    def _stamp_ns(self, state: CameraState, buf) -> int:
        anchor = self._dev.anchors.get()
        if anchor is None:
            return time.time_ns()
        if self._time_source == "rtsp_pts":
            pts = buf.pts
            if pts != Gst.CLOCK_TIME_NONE:
                pts = int(pts)
                last = state.mapper.last_stream_ns()
                if last is not None and pts + 1_000_000_000 < last:
                    # The device restarted the stream underneath us and PTS
                    # jumped back; start a fresh offset instead of mixing.
                    state.mapper.reset()
                if not state.mapper.ready():
                    state.mapper.add_pair(pts, anchor.boottime_now())
                boottime = state.mapper.map(pts)
                if boottime is not None:
                    return anchor.to_epoch_ns(boottime)
        return time.time_ns()

    def _publish(self, state: CameraState, frame, width: int, height: int,
                 stamp_ns: int) -> None:
        if self._publish_raw:
            msg = self._bridge.cv2_to_imgmsg(frame, encoding="bgr8")
            msg.header.stamp.sec = stamp_ns // 1_000_000_000
            msg.header.stamp.nanosec = stamp_ns % 1_000_000_000
            msg.header.frame_id = state.frame_id
            self._pub_raw[state.cam_id].publish(msg)
        if self._publish_compressed:
            ok, encoded = cv2.imencode(
                ".jpg", frame, [int(cv2.IMWRITE_JPEG_QUALITY), self._jpeg_quality])
            if ok:
                msg = CompressedImage()
                msg.header.stamp.sec = stamp_ns // 1_000_000_000
                msg.header.stamp.nanosec = stamp_ns % 1_000_000_000
                msg.header.frame_id = state.frame_id
                msg.format = "jpeg"
                msg.data = encoded.tobytes()
                self._pub_comp[state.cam_id].publish(msg)
        info = self._make_camera_info(state, width, height, stamp_ns)
        self._pub_info[state.cam_id].publish(info)

    # ── camera info ─────────────────────────────────────────────────────
    def _load_camera_info(self, path: str) -> dict:
        if not path:
            return {}
        if path.startswith("file://"):
            path = path[len("file://"):]
        try:
            import yaml

            with open(os.path.expanduser(path), "r", encoding="utf-8") as fh:
                data = yaml.safe_load(fh) or {}
            self.get_logger().info("camera info loaded from %s", path)
            return data
        except Exception as exc:  # noqa: BLE001
            self.get_logger().warning("camera info %s not loaded: %s", path, exc)
            return {}

    def _make_camera_info(self, state: CameraState, width: int, height: int,
                          stamp_ns: int) -> CameraInfo:
        info = CameraInfo()
        info.header.stamp.sec = stamp_ns // 1_000_000_000
        info.header.stamp.nanosec = stamp_ns % 1_000_000_000
        info.header.frame_id = state.frame_id
        info.width = width
        info.height = height
        calib = self._calib.get(state.cam_id) or {}
        if calib:
            try:
                info.distortion_model = calib.get("distortion_model", "plumb_bob")
                info.d = [float(v) for v in self._matrix_data(calib, "distortion_coefficients")]
                info.k = [float(v) for v in self._matrix_data(calib, "camera_matrix")]
                info.r = [float(v) for v in self._matrix_data(calib, "rectification_matrix")]
                info.p = [float(v) for v in self._matrix_data(calib, "projection_matrix")]
                if len(info.k) != 9 or len(info.r) != 9 or len(info.p) != 12:
                    raise ValueError("unexpected matrix sizes")
            except Exception as exc:  # noqa: BLE001
                self.get_logger().warning(
                    "cam%d camera info is unusable (%s); using placeholders",
                    state.cam_id, exc)
                self._fill_placeholder(info, width, height)
        else:
            self._fill_placeholder(info, width, height)
        return info

    @staticmethod
    def _matrix_data(calib: dict, key: str) -> list:
        value = calib.get(key) or {}
        if isinstance(value, dict):
            return value.get("data") or []
        if isinstance(value, list):
            return value
        return []

    @staticmethod
    def _fill_placeholder(info: CameraInfo, width: int, height: int) -> None:
        # A usable placeholder, not a calibration: fx=fy=max(w,h), principal point centered.
        f = float(max(width, height))
        cx = (width - 1) / 2.0
        cy = (height - 1) / 2.0
        info.distortion_model = "plumb_bob"
        info.d = [0.0, 0.0, 0.0, 0.0, 0.0]
        info.k = [f, 0.0, cx, 0.0, f, cy, 0.0, 0.0, 1.0]
        info.r = [1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0]
        info.p = [f, 0.0, cx, 0.0, 0.0, f, cy, 0.0, 0.0, 0.0, 1.0, 0.0]

    # ── supervision ─────────────────────────────────────────────────────
    def _watchdog(self) -> None:
        if self._stopping:
            return
        now = time.time()
        if now < self._thermal_pause_until:
            return
        if now - self._last_presence_check >= 5.0:
            self._last_presence_check = now
            try:
                present = self._present_ids()
            except DeviceError as exc:
                self.get_logger().warning("camera.list failed: %s", exc)
                present = set(self._target_ids)
            wanted = [cam_id for cam_id in self._ids
                      if cam_id in present and self._stream_wanted.get(cam_id, True)]
            if wanted != self._target_ids:
                self.get_logger().warning(
                    "camera set changed: %s -> %s", self._target_ids, wanted)
                self._schedule_restart("camera presence changed")
                return
        for cam_id in self._target_ids:
            state = self._states[cam_id]
            if state.running and now - state.last_frame > self._watchdog_s:
                self._schedule_restart(f"cam{cam_id} no frames")
                return

    def _on_device_event(self, event: dict) -> None:
        name = event.get("event")
        data = event.get("data") or {}
        if name != "camera.stream.down":
            return
        try:
            cam_id = int(data.get("cam", -1))
        except (TypeError, ValueError):
            return
        if cam_id in self._ids and not self._stopping:
            reason = str(data.get("reason") or "")
            self.get_logger().warning(
                "cam%d device stream down: %s", cam_id, reason)
            if reason == "thermal":
                # Level 2 stops every stream and refuses starts; retrying
                # immediately only keeps the SoC warm.
                self._thermal_pause_until = time.time() + 30.0
                self.get_logger().warning(
                    "thermal stop: pausing camera restarts for 30 s")
                self._start_thermal_retry()
                return
            self._schedule_restart(f"cam{cam_id} device stream down")

    def _on_stream_control(self, msg: String) -> None:
        """Honor StreamControl start/stop: a stopped camera must stay stopped.

        Without this the camera node's watchdog would start the device stream
        again a second after a client intentionally stopped it, which is what
        made stream switching look like an 8 s stall.

        The control node publishes the complete per-camera state (retained),
        so a camera node that restarts also restores cameras that were
        stopped earlier instead of falling back to "all running".
        """
        try:
            data = json.loads(msg.data)
        except Exception:  # noqa: BLE001 - ignore malformed control messages
            self.get_logger().warning("bad stream control message: %r", msg.data)
            return
        self._control_state_seen = True

        updates: dict[int, bool] = {}
        states = data.get("states")
        if isinstance(states, dict):
            for key, value in states.items():
                try:
                    cam_id = int(key)
                except (TypeError, ValueError):
                    continue
                if cam_id in self._ids:
                    updates[cam_id] = bool(value)
        elif "cam" in data and "start" in data:
            try:
                cam_id = int(data["cam"])
                updates[cam_id] = bool(data["start"])
            except (TypeError, ValueError):
                self.get_logger().warning("bad stream control message: %r", msg.data)
                return
        if not updates:
            return

        stopped: list[int] = []
        start_needed: list[int] = []
        for cam_id, start in updates.items():
            previous = self._stream_wanted.get(cam_id, True)
            self._stream_wanted[cam_id] = start
            if start:
                state = self._states.get(cam_id)
                if state is None or not state.running:
                    start_needed.append(cam_id)
            elif previous:
                stopped.append(cam_id)

        if not self._ready:
            # Startup: _start_device_stream() already filters by _stream_wanted.
            return

        if stopped:
            with self._lock:
                for cam_id in stopped:
                    self._stop_pipeline_locked(self._states[cam_id])
                # Keep only cameras that were actually streaming and are still
                # wanted; a wanted-but-absent camera must not become a target.
                self._target_ids = [i for i in self._target_ids
                                    if self._stream_wanted.get(i, True)]
            self.get_logger().info(
                "stream control: cam%s stopped, not restarting",
                ",".join(str(cam_id) for cam_id in stopped))
        if start_needed:
            self._schedule_restart(
                "stream control start cam%s" % ",".join(str(c) for c in start_needed),
                delay=0.2)

    def _schedule_restart(self, reason: str, delay: float | None = None) -> None:
        with self._lock:
            if self._stopping or self._restart_scheduled:
                return
            if time.time() < self._thermal_pause_until:
                return
            if not any(self._stream_wanted.get(i, True) for i in self._ids):
                return
            self._restart_delay = self._restart_backoff if delay is None else delay
            self._restart_scheduled = True
        self.get_logger().warning("restarting cameras in %.1fs: %s",
                                  self._restart_delay, reason)
        threading.Thread(target=self._restart_worker, daemon=True,
                         name="regoggles-camera-restart").start()

    def _start_thermal_retry(self) -> None:
        """Wake up once the thermal pause expires and restart the streams."""
        with self._lock:
            if self._thermal_retry_started:
                return
            self._thermal_retry_started = True

        def worker() -> None:
            while not self._stopping:
                remaining = self._thermal_pause_until - time.time()
                if remaining <= 0:
                    break
                time.sleep(min(1.0, remaining))
            with self._lock:
                self._thermal_retry_started = False
            if not self._stopping and any(
                    self._stream_wanted.get(i, True) for i in self._ids):
                self._schedule_restart("thermal cooldown elapsed", delay=0.2)

        threading.Thread(target=worker, daemon=True,
                         name="regoggles-thermal-retry").start()

    def _restart_worker(self) -> None:
        snapshot = None
        try:
            time.sleep(self._restart_delay)
            if self._stopping:
                return
            with self._lock:
                snapshot = dict(self._stream_wanted)
                self._stop_all_pipelines_locked()
            try:
                present = self._present_ids()
            except DeviceError as exc:
                self.get_logger().warning("camera.list failed: %s", exc)
                return
            targets = [cam_id for cam_id in self._ids
                       if cam_id in present and self._stream_wanted.get(cam_id, True)]
            if not targets:
                self._target_ids = []
                if not any(self._stream_wanted.get(i, True) for i in self._ids):
                    self.get_logger().info("requested cameras are stopped")
                else:
                    self.get_logger().warning("no requested camera is present")
                return
            if self._device_streams_active(targets):
                # Keep the healthy device stream; only restart host pipelines.
                # The control node starts the device stream just before it
                # publishes stream control, and `running` turns true before
                # the RTSP paths answer.  Probe first: building the pipeline
                # too early costs one bus error and a 1 s retry.
                self._refresh_status()
                deadline = time.time() + 3.0
                for cam_id in targets:
                    state = self._states[cam_id]
                    if not state.url:
                        continue
                    remaining = max(0.5, deadline - time.time())
                    if not self._wait_rtsp_ready(state.url, timeout=remaining):
                        self.get_logger().warning(
                            "RTSP %s not ready; starting pipelines anyway",
                            state.url)
                self._start_pipelines(targets)
                self._target_ids = targets
            else:
                self._stop_device_stream()
                time.sleep(0.3)
                if self._stopping:
                    return
                self._target_ids = self._start_device_stream()
                self._start_pipelines(self._target_ids)
        except Exception as exc:  # noqa: BLE001
            msg = str(exc).lower()
            if "too hot" in msg or "thermal" in msg:
                self._thermal_pause_until = time.time() + 30.0
                self.get_logger().warning(
                    "camera restart refused by thermal policy; retrying in 30 s")
                self._start_thermal_retry()
            else:
                self.get_logger().error("camera restart failed: %s", exc)
        finally:
            with self._lock:
                self._restart_scheduled = False
                changed = snapshot is not None and snapshot != self._stream_wanted
            if changed and not self._stopping:
                self._schedule_restart("stream state changed during restart",
                                       delay=0.2)

    def _refresh_anchor(self) -> None:
        try:
            self._dev.refresh_anchor()
        except Exception as exc:  # noqa: BLE001
            self.get_logger().warning("anchor refresh failed: %s", exc)

    def destroy_node(self) -> bool:
        self._stopping = True
        with self._lock:
            self._stop_all_pipelines_locked()
        self._stop_device_stream()
        try:
            self._glib_loop.quit()
        except Exception:  # noqa: BLE001
            pass
        self._dev.close()
        return super().destroy_node()


def main(args=None) -> None:
    rclpy.init(args=args)
    node = None
    try:
        node = CameraNode()
        rclpy.spin(node)
    except KeyboardInterrupt:
        pass
    except Exception as exc:  # noqa: BLE001
        if node is not None:
            node.get_logger().fatal(f"camera node failed: {exc}")
        else:
            print(f"regoggles_camera failed: {exc}")
        raise
    finally:
        if node is not None:
            node.destroy_node()
        rclpy.shutdown()


if __name__ == "__main__":
    main()