"""Audio: record a WAV on the device, then publish it as ROS audio.

The device has no live audio stream endpoint (RTSP preview has no sound). This
node therefore uses the supported "record, then publish" path:

  capture.start {types:["audio"], duration_s:N}
  -> wait for the session to close
  -> download audio.wav + audio.timing
  -> AudioDataStamped chunks on /regoggles/audio/raw

Set ``audio_auto_record`` to false and call ``/regoggles/audio/record_once``
(or use the AudioRecord action in control_node) for on-demand recording.
Timestamps come from ``audio.timing`` (device CLOCK_BOOTTIME) mapped with the
sys.info anchor; the chunk header stamp is therefore in the past relative to
wall time, which is expected for the record-then-publish path.
"""
from __future__ import annotations

import os
import shutil
import tempfile
import threading
import time

import rclpy
from audio_common_msgs.msg import AudioDataStamped, AudioInfo
from .log_compat import CompatNode as Node
from rclpy.qos import (
    DurabilityPolicy,
    HistoryPolicy,
    QoSProfile,
    ReliabilityPolicy,
)
from std_srvs.srv import Trigger

from .audio_utils import parse_timing, read_wav, ts_for_frame
from .device import DeviceClient, DeviceConfig, DeviceError


class AudioNode(Node):
    def __init__(self) -> None:
        super().__init__("regoggles_audio")

        self.declare_parameter("device_host", "192.168.9.1")
        self.declare_parameter("device_port", 80)
        self.declare_parameter("device_user", "root")
        self.declare_parameter("device_password_env", "REGOGGLES_PW")
        self.declare_parameter("device_token_env", "REGOGGLES_TOKEN")
        self.declare_parameter("device_timeout_s", 20.0)
        self.declare_parameter("resync_period_s", 600.0)
        self.declare_parameter("audio_auto_record", True)
        self.declare_parameter("audio_record_s", 10.0)
        self.declare_parameter("audio_interval_s", 1.0)
        self.declare_parameter("audio_mics", [0, 1])
        self.declare_parameter("audio_gain_db", 0)
        self.declare_parameter("audio_enc", False)
        self.declare_parameter("audio_chunk_ms", 100)
        self.declare_parameter("audio_publish_realtime", False)
        self.declare_parameter("audio_keep_files", False)
        self.declare_parameter("frame_prefix", "regoggles")

        self._auto = bool(self.get_parameter("audio_auto_record").value)
        self._record_s = float(self.get_parameter("audio_record_s").value)
        self._interval_s = float(self.get_parameter("audio_interval_s").value)
        self._mics = [int(v) for v in self.get_parameter("audio_mics").value]
        self._gain_db = int(self.get_parameter("audio_gain_db").value)
        self._enc = bool(self.get_parameter("audio_enc").value)
        self._chunk_ms = int(self.get_parameter("audio_chunk_ms").value)
        self._realtime = bool(self.get_parameter("audio_publish_realtime").value)
        self._keep = bool(self.get_parameter("audio_keep_files").value)
        self._frame_id = f"{str(self.get_parameter('frame_prefix').value)}_mic_link"

        qos_audio = QoSProfile(
            history=HistoryPolicy.KEEP_LAST,
            depth=50,
            reliability=ReliabilityPolicy.RELIABLE,
            durability=DurabilityPolicy.VOLATILE,
        )
        qos_info = QoSProfile(
            history=HistoryPolicy.KEEP_LAST,
            depth=1,
            reliability=ReliabilityPolicy.RELIABLE,
            durability=DurabilityPolicy.TRANSIENT_LOCAL,
        )
        self._pub_audio = self.create_publisher(AudioDataStamped, "/regoggles/audio/raw", qos_audio)
        self._pub_info = self.create_publisher(AudioInfo, "/regoggles/audio/info", qos_info)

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
        self._stop = threading.Event()
        self._trigger = threading.Event()
        self._active_session = None
        self._worker = threading.Thread(target=self._run, daemon=True,
                                       name="regoggles-audio-worker")
        self._worker.start()
        self.create_service(Trigger, "/regoggles/audio/record_once", self._on_record_once)
        self.create_timer(600.0, self._refresh_anchor)
        self.get_logger().info(
            "audio node ready (auto=%s, record_s=%.1f, mics=%s, enc=%s)",
            self._auto, self._record_s, self._mics, self._enc,
        )

    # ── service ─────────────────────────────────────────────────────────
    def _on_record_once(self, request, response):
        if not self._auto:
            self._trigger.set()
            response.success = True
            response.message = "recording requested"
        else:
            response.success = False
            response.message = "audio_auto_record is true; disable it to use on-demand recording"
        return response

    # ── worker ──────────────────────────────────────────────────────────
    def _run(self) -> None:
        while not self._stop.is_set():
            try:
                if not self._auto:
                    if not self._trigger.wait(timeout=1.0):
                        continue
                    self._trigger.clear()
                self._record_once()
            except DeviceError as exc:
                self.get_logger().error("audio record failed: %s", exc)
            except Exception as exc:  # noqa: BLE001
                self.get_logger().exception("audio worker error: %s", exc)
            self._stop.wait(max(0.0, self._interval_s))

    def _capture_args(self) -> dict:
        args: dict = {"types": ["audio"], "duration_s": max(1, int(self._record_s))}
        if self._enc:
            args["enc"] = True
        else:
            if self._mics:
                args["audio_mics"] = self._mics
            args["audio_gain_db"] = self._gain_db
        return args

    def _record_once(self) -> None:
        args = self._capture_args()
        result = self._dev.call("regoggles.capture", "capture.start", args, retries=3)
        sid = str(result.get("id") or "")
        if not sid:
            raise DeviceError("regoggles.capture", "capture.start", None,
                              "capture.start returned no session id")
        self._active_session = sid
        self.get_logger().info("audio session %s started (%.1fs)", sid, self._record_s)
        try:
            status = self._wait_closed(sid, timeout=self._record_s + 30.0)
        finally:
            self._active_session = None
        if status.get("state") == "interrupted":
            self.get_logger().warning("audio session %s interrupted: %s",
                                      sid, status.get("error"))
        tmp = tempfile.mkdtemp(prefix="regoggles-audio-")
        try:
            wav_path = os.path.join(tmp, "audio.wav")
            timing_path = os.path.join(tmp, "audio.timing")
            self._dev.download_file(sid, "audio.wav", wav_path)
            try:
                self._dev.download_file(sid, "audio.timing", timing_path)
            except DeviceError:
                timing_path = ""
            self._publish_wav(wav_path, timing_path)
        finally:
            if self._keep:
                dest = os.path.join(os.path.expanduser("~"), "regoggles_audio")
                os.makedirs(dest, exist_ok=True)
                for name in ("audio.wav", "audio.timing"):
                    src = os.path.join(tmp, name)
                    if os.path.exists(src):
                        shutil.copy2(src, os.path.join(dest, f"{sid}-{name}"))
                self.get_logger().info("audio files kept in %s", dest)
            shutil.rmtree(tmp, ignore_errors=True)

    def _wait_closed(self, sid: str, timeout: float) -> dict:
        deadline = time.time() + timeout
        last = {}
        while time.time() < deadline and not self._stop.is_set():
            last = self._dev.call("regoggles.capture", "capture.status", {})
            if str(last.get("id") or "") == sid and not last.get("active", False):
                state = last.get("state")
                if state in ("closed", "interrupted"):
                    return last
            time.sleep(0.5)
        # Best effort: stop an overrunning session.
        try:
            self._dev.call("regoggles.capture", "capture.stop", {})
        except Exception:  # noqa: BLE001
            pass
        return last

    def _publish_wav(self, wav_path: str, timing_path: str) -> None:
        info = read_wav(wav_path)
        if not info.frames:
            self.get_logger().warning("audio.wav is empty")
            return
        anchor = self._dev.anchors.get()
        if anchor is None:
            self.get_logger().warning("no time anchor; cannot stamp audio")
            return
        points = parse_timing(timing_path) if timing_path else []

        info_msg = AudioInfo()
        info_msg.channels = info.channels
        info_msg.sample_rate = info.rate
        info_msg.sample_format = "S16LE"
        info_msg.bitrate = info.rate * info.channels * info.sampwidth * 8
        info_msg.coding_format = "pcm"
        self._pub_info.publish(info_msg)

        chunk_frames = max(1, int(info.rate * self._chunk_ms / 1000.0))
        chunk_bytes = chunk_frames * info.bytes_per_frame
        total = len(info.data)
        start = 0
        frame = 0
        published = 0
        while start < total and not self._stop.is_set():
            end = min(start + chunk_bytes, total)
            chunk = info.data[start:end]
            ts_ns = ts_for_frame(points, frame, info.rate)
            if ts_ns is None:
                ts_ns = anchor.boottime_now() + int(frame / info.rate * 1e9)
            stamp_ns = anchor.to_epoch_ns(ts_ns)
            msg = AudioDataStamped()
            msg.header.stamp.sec = stamp_ns // 1_000_000_000
            msg.header.stamp.nanosec = stamp_ns % 1_000_000_000
            msg.header.frame_id = self._frame_id
            msg.audio.data = chunk
            self._pub_audio.publish(msg)
            published += len(chunk)
            if self._realtime:
                self._stop.wait(self._chunk_ms / 1000.0)
            else:
                time.sleep(0.001)
            start = end
            frame += chunk_frames
        self.get_logger().info(
            "published %d bytes / %.2fs audio (rate=%d ch=%d)",
            published, info.duration_s, info.rate, info.channels,
        )

    # ── housekeeping ────────────────────────────────────────────────────
    def _refresh_anchor(self) -> None:
        try:
            self._dev.refresh_anchor()
        except Exception as exc:  # noqa: BLE001
            self.get_logger().warning("anchor refresh failed: %s", exc)

    def destroy_node(self) -> bool:
        self._stop.set()
        self._trigger.set()
        if self._active_session:
            try:
                self._dev.call("regoggles.capture", "capture.stop", {})
            except Exception:  # noqa: BLE001
                pass
        self._worker.join(timeout=3.0)
        self._dev.close()
        return super().destroy_node()


def main(args=None) -> None:
    rclpy.init(args=args)
    node = None
    try:
        node = AudioNode()
        rclpy.spin(node)
    except KeyboardInterrupt:
        pass
    except Exception as exc:  # noqa: BLE001
        if node is not None:
            node.get_logger().fatal(f"audio node failed: {exc}")
        else:
            print(f"regoggles_audio failed: {exc}")
        raise
    finally:
        if node is not None:
            node.destroy_node()
        rclpy.shutdown()


if __name__ == "__main__":
    main()