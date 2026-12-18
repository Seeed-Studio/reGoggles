"""ROS2 device control: photo, stream, capture/record/audio actions.

One-shot operations are services; long-running operations are actions with
feedback and cancel. All of them call the device's ``/v1/call`` methods; the
feedback comes from ``capture.status`` / ``camera.status`` (no polling storm:
one status read per second per active goal).

The long tasks use ``regoggles.capture`` rather than the low-level
``camera.record.start`` because the latter requires an existing session
directory, and a host has no API to create one.
"""
from __future__ import annotations

import json
import threading
import time

import rclpy
from rclpy.action import ActionServer, CancelResponse, GoalResponse
from rclpy.callback_groups import ReentrantCallbackGroup
from rclpy.executors import MultiThreadedExecutor
from rclpy.qos import DurabilityPolicy, HistoryPolicy, QoSProfile, ReliabilityPolicy
from std_msgs.msg import String
from .log_compat import CompatNode as Node

from regoggles_ros2_interfaces.action import AudioRecord, Capture, Record
from regoggles_ros2_interfaces.srv import CapturePhoto, GetDeviceInfo, StreamControl

from .device import DeviceClient, DeviceConfig, DeviceError

CAPTURE_TYPES = {"video0", "video1", "audio", "imu0", "imu1", "tof"}


class ControlNode(Node):
    def __init__(self) -> None:
        super().__init__("regoggles_control")

        self.declare_parameter("device_host", "192.168.9.1")
        self.declare_parameter("device_port", 80)
        self.declare_parameter("device_user", "root")
        self.declare_parameter("device_password_env", "REGOGGLES_PW")
        self.declare_parameter("device_token_env", "REGOGGLES_TOKEN")
        self.declare_parameter("device_timeout_s", 20.0)
        self.declare_parameter("resync_period_s", 600.0)
        self.declare_parameter("control_allow_photo", True)
        self.declare_parameter("control_allow_record", True)
        self.declare_parameter("control_allow_capture", True)
        # 0.0.8 fixed the media-pipeline teardown crash that made a photo during
        # streaming wedge camerad (0.0.6); on 0.0.8 a stream-side photo costs
        # one frame gap (~0.5 s) and the stream continues.  Keep the guard
        # available for older images, but do not block by default.
        self.declare_parameter("control_photo_require_idle", False)
        self.declare_parameter("control_photo_retry_s", 3.0)

        self._allow_photo = bool(self.get_parameter("control_allow_photo").value)
        self._allow_record = bool(self.get_parameter("control_allow_record").value)
        self._allow_capture = bool(self.get_parameter("control_allow_capture").value)
        self._photo_require_idle = bool(
            self.get_parameter("control_photo_require_idle").value)
        self._photo_retry_s = float(self.get_parameter("control_photo_retry_s").value)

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
        self._stream_lock = threading.Lock()
        self._stream_state: dict[int, bool] = {}
        # Retained state: the camera node may restart after a stream was
        # stopped on purpose. A volatile "last change" message would be lost
        # and the camera node would fall back to its all-running default.
        qos_stream_control = QoSProfile(
            history=HistoryPolicy.KEEP_LAST,
            depth=1,
            reliability=ReliabilityPolicy.RELIABLE,
            durability=DurabilityPolicy.TRANSIENT_LOCAL,
        )
        self._pub_stream_control = self.create_publisher(
            String, "/regoggles/camera/stream_control", qos_stream_control)
        self._seed_stream_state()

        group = ReentrantCallbackGroup()
        self.create_service(CapturePhoto, "/regoggles/photo/capture", self._srv_photo,
                            callback_group=group)
        self.create_service(StreamControl, "/regoggles/camera/stream", self._srv_stream,
                            callback_group=group)
        self.create_service(GetDeviceInfo, "/regoggles/device/info", self._srv_info,
                            callback_group=group)

        self._capture_server = ActionServer(
            self, Capture, "/regoggles/capture",
            execute_callback=self._execute_capture,
            goal_callback=self._goal_capture,
            cancel_callback=self._cancel,
            callback_group=group,
        )
        self._record_server = ActionServer(
            self, Record, "/regoggles/record",
            execute_callback=self._execute_record,
            goal_callback=self._goal_record,
            cancel_callback=self._cancel,
            callback_group=group,
        )
        self._audio_server = ActionServer(
            self, AudioRecord, "/regoggles/audio/record",
            execute_callback=self._execute_audio,
            goal_callback=self._goal_audio,
            cancel_callback=self._cancel,
            callback_group=group,
        )
        self.get_logger().info("control services/actions ready")

    # ── services ────────────────────────────────────────────────────────
    def _srv_photo(self, request, response):
        if not self._allow_photo:
            response.ok = False
            response.error = "photo control disabled by control_allow_photo"
            return response
        args: dict = {"cam": int(request.cam)}
        if request.quality:
            args["quality"] = int(request.quality)
        if request.dir:
            args["dir"] = request.dir
        if self._photo_require_idle:
            try:
                status = self._dev.call("regoggles.camera", "camera.status", {})
            except DeviceError as exc:
                response.ok = False
                response.error = str(exc)
                return response
            active = [int(c.get("id", -1)) for c in status.get("cams", [])
                      if c.get("active")]
            if status.get("running") or active:
                response.ok = False
                response.error = (
                    "camera stream is active (cams %s); stop it first: the 0.0.6 "
                    "media process can hang when a photo runs during streaming"
                    % active)
                return response
        result = None
        for attempt in range(2):
            try:
                result = self._dev.call(
                    "regoggles.camera", "camera.photo.capture", args)
                break
            except DeviceError as exc:
                transient = exc.is_busy or "internal error" in exc.message.lower()
                if attempt == 0 and transient and self._photo_retry_s > 0:
                    self.get_logger().warning(
                        "photo capture busy (%s); retrying in %.1fs",
                        exc, self._photo_retry_s)
                    time.sleep(self._photo_retry_s)
                    continue
                response.ok = False
                response.error = str(exc)
                return response
        response.ok = bool(result.get("ok", True))
        response.session_id = str(result.get("id") or "")
        response.file = str(result.get("file") or "")
        response.width = int(result.get("w") or 0)
        response.height = int(result.get("h") or 0)
        response.bytes = int(result.get("bytes") or 0)
        return response

    def _seed_stream_state(self) -> None:
        """Adopt the device's current stream state so a node restart is safe."""
        try:
            status = self._dev.call("regoggles.camera", "camera.status", {})
        except DeviceError as exc:
            self.get_logger().warning("camera.status failed at startup: %s", exc)
            return
        state: dict[int, bool] = {}
        if status.get("running"):
            for cam in status.get("cams", []):
                try:
                    state[int(cam.get("id", -1))] = bool(cam.get("active"))
                except (TypeError, ValueError):
                    continue
        self._stream_state = state
        self._publish_stream_state_map()

    def _publish_stream_state_map(self) -> None:
        """Publish the complete per-camera state (retained, depth 1)."""
        msg = String()
        msg.data = json.dumps({
            "states": {str(cam): value for cam, value in sorted(self._stream_state.items())}
        })
        self._pub_stream_control.publish(msg)

    def _publish_stream_state(self, cam: int, start: bool) -> None:
        if self._stream_state.get(cam) == start:
            return
        self._stream_state[cam] = start
        msg = String()
        # "cam"/"start" keeps older camera nodes working; "states" is the full
        # picture a restarted camera node needs to restore every camera.
        msg.data = json.dumps({
            "cam": cam,
            "start": start,
            "states": {str(c): value for c, value in sorted(self._stream_state.items())},
        })
        self._pub_stream_control.publish(msg)

    def _srv_stream(self, request, response):
        cam = int(request.cam)
        with self._stream_lock:
            return self._srv_stream_locked(cam, bool(request.start), request, response)

    def _srv_stream_locked(self, cam, start, request, response):
        if start:
            args: dict = {"cam": cam, "sinks": ["rtsp"]}
            main = {}
            if request.width:
                main["w"] = int(request.width)
            if request.height:
                main["h"] = int(request.height)
            if request.fps:
                main["fps"] = int(request.fps)
            if request.bitrate:
                main["bitrate"] = int(request.bitrate)
            if main:
                args["main"] = main
            try:
                result = self._dev.call("regoggles.camera", "camera.stream.start", args)
            except DeviceError as exc:
                response.ok = False
                response.error = str(exc)
                return response
            response.ok = True
            response.session_id = str(result.get("session_id") or "")
            response.rtsp_url = str(result.get("url") or "")
            self._publish_stream_state(cam, True)
        else:
            try:
                self._dev.call("regoggles.camera", "camera.stream.stop", {"cam": cam})
            except DeviceError as exc:
                if not exc.is_not_found:   # stopping an already-stopped stream is idempotent
                    response.ok = False
                    response.error = str(exc)
                    return response
            response.ok = True
            self._publish_stream_state(cam, False)
        return response

    def _srv_info(self, request, response):
        try:
            info = self._dev.call("regoggles.system", "sys.info", {})
            periph = self._dev.call("regoggles.system", "sys.peripherals", {})
        except DeviceError as exc:
            response.error = str(exc)
            return response
        anchor = info.get("anchor") or {}
        response.model = str(info.get("model") or "")
        response.serial = str(info.get("serial") or "")
        response.fw_version = str(info.get("fw_version") or "")
        response.slot = str(info.get("slot") or "")
        response.uptime_s = int(info.get("uptime_s") or 0)
        response.clock_valid = bool(info.get("clock_valid", False))
        response.anchor_boottime_ns = int(anchor.get("boottime_ns") or 0)
        response.anchor_epoch_ms = int(anchor.get("epoch_ms") or 0)
        response.peripherals = [
            f"{p.get('id')}:{p.get('type')}:{p.get('present')}"
            for p in (periph.get("peripherals") or [])
        ]
        return response

    # ── action goal validation ──────────────────────────────────────────
    def _goal_capture(self, request):
        if not self._allow_capture:
            return GoalResponse.REJECT
        types = [str(t) for t in request.types]
        return GoalResponse.ACCEPT if types and set(types) <= CAPTURE_TYPES else GoalResponse.REJECT

    def _goal_record(self, request):
        if not self._allow_record:
            return GoalResponse.REJECT
        return GoalResponse.ACCEPT

    def _goal_audio(self, request):
        return GoalResponse.ACCEPT if self._allow_capture or self._allow_record else GoalResponse.REJECT

    @staticmethod
    def _cancel(goal_handle):
        return CancelResponse.ACCEPT

    # ── shared capture execution ────────────────────────────────────────
    @staticmethod
    def _with_capture_hint(exc: DeviceError) -> DeviceError:
        """Explain the single-session conflict when the audio node is busy."""
        if "capture is in progress" not in exc.message.lower():
            return exc
        return DeviceError(
            exc.obj, exc.method, exc.status,
            f"{exc.message}; the audio node's auto-record owns the single "
            "capture session. Launch with audio_auto_record:=false, and add "
            "'audio' to this capture's types when the session needs sound",
            auth=exc.auth, http=exc.http,
        )

    def _start_capture(self, types, segment_s, duration_s, imu_odr,
                       audio_mode, audio_mics, audio_gain_db, auto_resume) -> str:
        args: dict = {"types": list(types)}
        if segment_s:
            args["segment_s"] = int(segment_s)
        if duration_s:
            args["duration_s"] = int(duration_s)
        if imu_odr:
            args["imu_odr"] = int(imu_odr)
        if audio_mode:
            args["audio_mode"] = str(audio_mode)
        if audio_mics:
            args["audio_mics"] = [int(v) for v in audio_mics]
        if audio_gain_db:
            args["audio_gain_db"] = int(audio_gain_db)
        if auto_resume:
            args["auto_resume"] = True
        try:
            result = self._dev.call("regoggles.capture", "capture.start", args)
        except DeviceError as exc:
            raise self._with_capture_hint(exc) from exc
        sid = str(result.get("id") or "")
        if not sid:
            raise DeviceError("regoggles.capture", "capture.start", None,
                              "capture.start returned no session id")
        return sid

    def _run_capture(self, goal_handle, sid: str, result_cls):
        """Poll one status per second, publish feedback, honor cancel."""
        last = {}
        mismatch = 0
        while rclpy.ok():
            try:
                last = self._dev.call("regoggles.capture", "capture.status", {})
            except DeviceError as exc:
                result = result_cls.Result()
                result.ok = False
                result.session_id = sid
                result.error = str(exc)
                goal_handle.abort()
                return result
            if str(last.get("id") or "") != sid:
                # The status may still name the previous session for a moment.
                mismatch += 1
                if mismatch >= 5:
                    break
                time.sleep(1.0)
                continue
            mismatch = 0
            state = str(last.get("state") or "")
            elapsed = int(last.get("elapsed_s") or 0)
            tracks = [str(t) for t in (last.get("types") or [])]
            if goal_handle.is_cancel_requested:
                try:
                    self._dev.call("regoggles.capture", "capture.stop", {})
                except DeviceError as exc:
                    self.get_logger().warning("capture.stop on cancel failed: %s", exc)
                self._wait_inactive(sid, timeout=30.0)
                result = result_cls.Result()
                result.ok = False
                result.session_id = sid
                result.error = "canceled"
                goal_handle.canceled()
                return result
            if not last.get("active", False) and state in ("closed", "interrupted"):
                break
            feedback = result_cls.Feedback()
            feedback.state = state
            feedback.elapsed_s = elapsed
            feedback.active_tracks = tracks
            feedback.error = str(last.get("error") or "")
            goal_handle.publish_feedback(feedback)
            time.sleep(1.0)

        result = result_cls.Result()
        result.ok = str(last.get("state") or "") == "closed"
        result.session_id = sid
        result.dir = str(last.get("dir") or "")
        result.files = self._files_from_status(last)
        result.total_bytes = int(self._total_bytes(last))
        result.error = str(last.get("error") or "")
        if result.ok:
            goal_handle.succeed()
        else:
            goal_handle.abort()
        return result

    def _wait_inactive(self, sid: str, timeout: float) -> None:
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                status = self._dev.call("regoggles.capture", "capture.status", {})
            except DeviceError:
                return
            if str(status.get("id") or "") == sid and not status.get("active", False):
                return
            time.sleep(0.5)

    @staticmethod
    def _files_from_status(status: dict) -> list[str]:
        files: list[str] = []
        for track in (status.get("tracks") or {}).values():
            if not isinstance(track, dict):
                continue
            if track.get("file"):
                files.append(str(track["file"]))
            files.extend(str(f) for f in (track.get("files") or []))
        return files

    @staticmethod
    def _total_bytes(status: dict) -> int:
        total = 0
        for track in (status.get("tracks") or {}).values():
            if isinstance(track, dict):
                try:
                    total += int(track.get("bytes") or 0)
                except (TypeError, ValueError):
                    pass
        return total

    # ── actions ─────────────────────────────────────────────────────────
    def _execute_capture(self, goal_handle):
        request = goal_handle.request
        try:
            sid = self._start_capture(
                request.types, request.segment_s, request.duration_s,
                request.imu_odr, request.audio_mode, request.audio_mics,
                request.audio_gain_db, request.auto_resume)
        except DeviceError as exc:
            result = Capture.Result()
            result.ok = False
            result.error = str(exc)
            goal_handle.abort()
            return result
        self.get_logger().info("capture action started session %s", sid)
        return self._run_capture(goal_handle, sid, Capture)

    def _execute_record(self, goal_handle):
        request = goal_handle.request
        cams = [int(c) for c in request.cams] or [0]
        types = [f"video{c}" for c in cams]
        if request.audio_mode or request.audio_mics or request.audio_gain_db:
            types.append("audio")
        try:
            sid = self._start_capture(
                types, request.segment_s, request.duration_s,
                0, request.audio_mode, request.audio_mics,
                request.audio_gain_db, False)
        except DeviceError as exc:
            result = Record.Result()
            result.ok = False
            result.error = str(exc)
            goal_handle.abort()
            return result
        self.get_logger().info("record action started session %s", sid)
        return self._run_capture(goal_handle, sid, Record)

    def _execute_audio(self, goal_handle):
        request = goal_handle.request
        args: dict = {"types": ["audio"]}
        if request.duration_s:
            args["duration_s"] = int(request.duration_s)
        if request.enc:
            args["enc"] = True
        else:
            if request.mics:
                args["audio_mics"] = [int(v) for v in request.mics]
            if request.gain_db:
                args["audio_gain_db"] = int(request.gain_db)
        try:
            start = self._dev.call("regoggles.capture", "capture.start", args)
        except DeviceError as exc:
            exc = self._with_capture_hint(exc)
            result = AudioRecord.Result()
            result.ok = False
            result.error = str(exc)
            goal_handle.abort()
            return result
        sid = str(start.get("id") or "")
        result = self._run_capture(goal_handle, sid, AudioRecord)
        if result.ok:
            result.file = "audio.wav"
        result.bytes = result.total_bytes
        return result

    def destroy_node(self) -> bool:
        self._dev.close()
        return super().destroy_node()


def main(args=None) -> None:
    rclpy.init(args=args)
    node = None
    try:
        node = ControlNode()
        executor = MultiThreadedExecutor(num_threads=8)
        executor.add_node(node)
        executor.spin()
    except KeyboardInterrupt:
        pass
    except Exception as exc:  # noqa: BLE001
        if node is not None:
            node.get_logger().fatal(f"control node failed: {exc}")
        else:
            print(f"regoggles_control failed: {exc}")
        raise
    finally:
        if node is not None:
            node.destroy_node()
        rclpy.shutdown()


if __name__ == "__main__":
    main()