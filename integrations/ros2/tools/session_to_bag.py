#!/usr/bin/env python3
"""session_to_bag.py — convert a device capture session into a rosbag2 bag.

Works on a session already copied off the glasses (``--session-dir``) or
downloads it over Wi-Fi/USB first (``--session ID``, repeatable).  Topics
match the live bridge so the same tools (RViz, camera_calibration, Kalibr,
rosbag play) work on both:

    /regoggles/imu<N>/data_raw        sensor_msgs/msg/Imu
    /regoggles/cam<N>/image_raw       sensor_msgs/msg/Image        (--video raw)
    /regoggles/cam<N>/image_compressed sensor_msgs/msg/CompressedImage
    /regoggles/cam<N>/camera_info     sensor_msgs/msg/CameraInfo   (with --camera-info)
    /regoggles/audio/raw              audio_common_msgs/msg/AudioDataStamped
    /regoggles/audio/info             audio_common_msgs/msg/AudioInfo

Timestamps are Unix epoch by default (``session.json`` anchor), i.e. the
same clock as live ROS data; ``--time-base boottime`` keeps the device's
CLOCK_BOOTTIME values instead.

Run it from a Jazzy workspace that has this bridge built:

    source /opt/ros/jazzy/setup.bash
    source install/setup.bash
    python3 tools/session_to_bag.py --session 20261214-070538 --out bags/demo

Requires PyAV (``pip install av``) for MP4 and OpenCV (ROS ships it) for
JPEG compression.  The device password comes from ``$REGOGGLES_PW`` /
``$REGOGGLES_PW_FILE`` / ``~/.regoggles_pw`` (same as the nodes).
"""
from __future__ import annotations

import argparse
import os
import sys
import tempfile
from typing import Optional

# Keep pure format helpers importable without a ROS environment.
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "src", "regoggles_ros2"))


class Args(argparse.Namespace):
    session: list[str]
    session_dir: list[str]
    host: str
    port: int
    user: str
    sdk_path: str
    work: str
    out: str
    overwrite: bool
    force_download: bool
    video: str
    jpeg_quality: int
    images_every: int
    imu: bool
    audio: bool
    camera_info: list[str]
    frame_prefix: str
    time_base: str
    audio_chunk_ms: int


# ── session acquisition ────────────────────────────────────────────────
def _list_session(dev, session_id: str) -> dict:
    page = dev.call("regoggles.files", "files.list", {"limit": 500})
    for rec in page.get("recordings", []):
        if rec.get("id") == session_id:
            return rec
    raise SystemExit(f"session {session_id} not found on the device")


def download_session(dev, session_id: str, dest: str, force: bool) -> str:
    """Download every file of one session into ``dest``; return the dir."""
    os.makedirs(dest, exist_ok=True)
    rec = _list_session(dev, session_id)
    names = [f["name"] for f in rec.get("files", []) if f.get("name")]
    if "session.json" not in names:
        names.append("session.json")
    for name in names:
        path = os.path.join(dest, name)
        wanted = None
        for entry in rec.get("files", []):
            if entry.get("name") == name:
                wanted = entry.get("size")
                break
        if not force and os.path.exists(path):
            if wanted is None or os.path.getsize(path) == wanted:
                continue
        print(f"  downloading {session_id}/{name} ...", flush=True)
        dev.download_file(session_id, name, path)
        if wanted is not None and os.path.getsize(path) != wanted:
            raise SystemExit(f"{name}: expected {wanted} bytes, "
                             f"got {os.path.getsize(path)}")
    return dest


# ── message building ───────────────────────────────────────────────────
def _stamp(ns: int):
    from builtin_interfaces.msg import Time

    t = Time()
    t.sec = ns // 1_000_000_000
    t.nanosec = ns % 1_000_000_000
    return t


def _header(ns: int, frame_id: str):
    from std_msgs.msg import Header

    h = Header()
    h.stamp = _stamp(ns)
    h.frame_id = frame_id
    return h


def _camera_info_from_yaml(path: str, width: int, height: int, ns: int, frame_id: str):
    from sensor_msgs.msg import CameraInfo

    import yaml

    with open(os.path.expanduser(path), "r", encoding="utf-8") as fh:
        calib = yaml.safe_load(fh) or {}
    info = CameraInfo()
    info.header = _header(ns, frame_id)
    info.width = int(calib.get("image_width") or width)
    info.height = int(calib.get("image_height") or height)
    info.distortion_model = calib.get("distortion_model", "plumb_bob")
    for attr, key, count in (("d", "distortion_coefficients", None),
                             ("k", "camera_matrix", 9),
                             ("r", "rectification_matrix", 9),
                             ("p", "projection_matrix", 12)):
        value = calib.get(key) or {}
        values = value.get("data") if isinstance(value, dict) else value
        values = [float(v) for v in (values or [])]
        if count is not None and len(values) != count:
            raise SystemExit(f"{path}: {key} has {len(values)} values, expected {count}")
        setattr(info, attr, values)
    return info


class BagWriter:
    """Thin rosbag2 sequential writer that creates topics on first use."""

    def __init__(self, uri: str) -> None:
        import rosbag2_py

        self._writer = rosbag2_py.SequentialWriter()
        storage = rosbag2_py.StorageOptions(uri=uri, storage_id="sqlite3")
        converter = rosbag2_py.ConverterOptions(
            input_serialization_format="cdr", output_serialization_format="cdr")
        self._writer.open(storage, converter)
        self._topics: set[str] = set()

    def write(self, topic: str, msg, type_name: str, stamp_ns: int) -> None:
        import rosbag2_py
        from rclpy.serialization import serialize_message

        if topic not in self._topics:
            self._writer.create_topic(rosbag2_py.TopicMetadata(
                id=len(self._topics), name=topic, type=type_name,
                serialization_format="cdr"))
            self._topics.add(topic)
        self._writer.write(topic, serialize_message(msg), int(stamp_ns))

    def close(self) -> None:
        self._writer.close()


class Exporter:
    def __init__(self, args: Args, bag: BagWriter, anchor: dict) -> None:
        self.args = args
        self.bag = bag
        self.anchor = anchor
        self.prefix = args.frame_prefix
        self._camera_info_cache: dict[tuple[int, str], object] = {}
        self.counts = {"imu": 0, "image": 0, "audio": 0}
        self.skipped: list[str] = []

    def _time(self, ts_ns: int) -> int:
        if self.args.time_base == "boottime":
            return int(ts_ns)
        from regoggles_ros2.session_formats import anchor_epoch_ns

        return anchor_epoch_ns(self.anchor, ts_ns)

    # ── IMU ────────────────────────────────────────────────────────────
    def write_imu(self, path: str) -> None:
        from regoggles_ros2.session_formats import RgimuTrack, iter_imu

        track = RgimuTrack(path)
        iid = track.shape[3:] if track.shape.startswith("imu") else "0"
        topic = f"/regoggles/imu{iid}/data_raw"
        frame_id = f"{self.prefix}_imu{iid}_link"
        from sensor_msgs.msg import Imu

        for ts, ax, ay, az, gx, gy, gz in iter_imu(track.samples):
            stamp = self._time(ts)
            msg = Imu()
            msg.header = _header(stamp, frame_id)
            msg.orientation_covariance[0] = -1.0
            msg.angular_velocity.x = gx
            msg.angular_velocity.y = gy
            msg.angular_velocity.z = gz
            msg.linear_acceleration.x = ax
            msg.linear_acceleration.y = ay
            msg.linear_acceleration.z = az
            for i in range(3):
                msg.angular_velocity_covariance[i * 4] = 1.0e-5
                msg.linear_acceleration_covariance[i * 4] = 1.0e-3
            self.bag.write(topic, msg, "sensor_msgs/msg/Imu", stamp)
            self.counts["imu"] += 1
        note = "" if track.bad_block is None else f" (truncated at byte {track.bad_block})"
        print(f"  {os.path.basename(path)}: {len(track.samples)} rows, "
              f"{track.duration_s():.2f} s{note}")

    # ── video ──────────────────────────────────────────────────────────
    def _camera_info(self, cam: int, width: int, height: int, ns: int, frame_id: str):
        path = None
        for spec in self.args.camera_info:
            name, _, value = spec.partition("=")
            if name.strip() in (f"cam{cam}", str(cam)):
                path = value.strip()
        if not path:
            return None
        key = (cam, path)
        if key not in self._camera_info_cache:
            self._camera_info_cache[key] = _camera_info_from_yaml(
                path, width, height, ns, frame_id)
        info = self._camera_info_cache[key]
        info.header = _header(ns, frame_id)
        return info

    def write_video(self, cam: int, files: list[str], timing_path: str) -> None:
        from regoggles_ros2.session_formats import read_video_timing

        segments = read_video_timing(timing_path)
        by_index = {s.index: s for s in segments}
        frame_id = f"{self.prefix}_cam{cam}_optical_frame"
        raw = self.args.video in ("raw", "both")
        compressed = self.args.video in ("compressed", "both")
        every = max(1, int(self.args.images_every))
        for path in files:
            index = _segment_index(path)
            seg = by_index.get(index)
            if seg is None:
                print(f"  warning: no .timing line for {os.path.basename(path)}; "
                      "using the first frame as anchor", file=sys.stderr)
            count = self._write_one_video(cam, path, seg, frame_id, raw, compressed, every)
            print(f"  {os.path.basename(path)}: {count} frames")

    def _write_one_video(self, cam: int, path: str, seg, frame_id: str,
                         raw: bool, compressed: bool, every: int) -> int:
        import av
        from sensor_msgs.msg import CompressedImage, Image
        from regoggles_ros2.session_formats import frame_ts_ns

        container = av.open(path)
        stream = container.streams.video[0]
        # Without a .timing line, anchor at the session start rather than 0.
        first_ts = (seg.first_ts_ns if seg is not None
                    else int(self.anchor["boottime_ns"]))
        base_pts_ns = None
        decoded = 0
        written = 0
        for frame in container.decode(stream):
            pts_ns = int(float(frame.pts * frame.time_base) * 1e9) if frame.pts is not None else None
            if base_pts_ns is None:
                base_pts_ns = 0 if pts_ns is None else pts_ns
            ts = frame_ts_ns(first_ts, base_pts_ns, pts_ns or 0)
            slot = decoded
            decoded += 1
            if slot % every:
                continue
            stamp = self._time(ts)
            width = frame.width
            height = frame.height
            if compressed:
                import cv2
                import numpy as np

                bgr = frame.to_ndarray(format="bgr24")
                ok, encoded = cv2.imencode(
                    ".jpg", bgr, [int(cv2.IMWRITE_JPEG_QUALITY), self.args.jpeg_quality])
                if not ok:
                    print("  warning: JPEG encode failed", file=sys.stderr)
                else:
                    msg = CompressedImage()
                    msg.header = _header(stamp, frame_id)
                    msg.format = "jpeg"
                    msg.data = encoded.tobytes()
                    self.bag.write(f"/regoggles/cam{cam}/image_compressed", msg,
                                   "sensor_msgs/msg/CompressedImage", stamp)
                    written += 1
            if raw:
                rgb = frame.to_ndarray(format="rgb24")
                msg = Image()
                msg.header = _header(stamp, frame_id)
                msg.height = height
                msg.width = width
                msg.encoding = "rgb8"
                msg.is_bigendian = 0
                msg.step = width * 3
                msg.data = rgb.tobytes()
                self.bag.write(f"/regoggles/cam{cam}/image_raw", msg,
                               "sensor_msgs/msg/Image", stamp)
                written += 1
            info = self._camera_info(cam, width, height, stamp, frame_id)
            if info is not None:
                self.bag.write(f"/regoggles/cam{cam}/camera_info", info,
                               "sensor_msgs/msg/CameraInfo", stamp)
            self.counts["image"] += 1
        container.close()
        return written

    # ── audio ──────────────────────────────────────────────────────────
    def write_audio(self, track: dict, base_dir: str,
                    video_tracks: Optional[dict] = None) -> None:
        from regoggles_ros2.audio_utils import (iter_chunks, parse_timing,
                                               read_wav, ts_for_frame)
        from audio_common_msgs.msg import AudioData, AudioDataStamped, AudioInfo

        mode = track.get("mode", "wav")
        timing = parse_timing(os.path.join(base_dir, track.get("timing") or "audio.timing"))
        if mode == "mp4":
            self._write_mp4_audio(track, base_dir, timing, video_tracks or {})
            return
        path = os.path.join(base_dir, track.get("file") or "audio.wav")
        if not os.path.exists(path):
            self.skipped.append(f"audio file {path} missing")
            return
        info = read_wav(path)
        meta = AudioInfo()
        meta.channels = info.channels
        meta.sample_rate = info.rate
        meta.sample_format = "S16LE"
        meta.bitrate = info.rate * info.channels * info.sampwidth * 8
        meta.coding_format = "WAVE"
        info_ts = timing[0][1] if timing else int(self.anchor["boottime_ns"])
        self.bag.write("/regoggles/audio/info", meta,
                       "audio_common_msgs/msg/AudioInfo", self._time(info_ts))
        chunks = 0
        for start_frame, _unused, data in iter_chunks(info, self.args.audio_chunk_ms):
            ts = ts_for_frame(timing, start_frame, info.rate)
            if ts is None:
                # No audio.timing: anchor at the session start.
                ts = int(self.anchor["boottime_ns"]) + int(
                    start_frame * 1e9 / info.rate)
            msg = AudioDataStamped()
            msg.header = _header(self._time(ts), f"{self.prefix}_mic")
            msg.audio = AudioData()
            msg.audio.data = data
            self.bag.write("/regoggles/audio/raw", msg,
                           "audio_common_msgs/msg/AudioDataStamped", self._time(ts))
            chunks += 1
        self.counts["audio"] += chunks
        print(f"  {os.path.basename(path)}: {info.duration_s:.2f} s, "
              f"{info.channels} ch @ {info.rate} Hz, {chunks} chunks")

    def _write_mp4_audio(self, track: dict, base_dir: str, timing: list,
                         video_tracks: dict) -> None:
        """Publish the AAC track muxed into each MP4 segment.

        Capture with ``video0 + audio`` defaults to ``audio_mode: mp4``: the
        audio is stereo AAC inside every segment, with PTS restarting at 0
        per segment. ``audio.timing`` is session-cumulative, so frames are
        counted across segments and timestamps come from that point list.
        """
        import av
        import numpy as np
        from regoggles_ros2.audio_utils import ts_for_frame
        from audio_common_msgs.msg import AudioData, AudioDataStamped, AudioInfo

        files: list[str] = []
        for key in sorted(video_tracks):
            if key.startswith("video"):
                files.extend(video_tracks[key].get("files") or [])
        files = [os.path.join(base_dir, f) for f in files
                 if os.path.exists(os.path.join(base_dir, f))]
        if not files:
            self.skipped.append("audio mode 'mp4' but no video segments found")
            return

        chunk_frames = max(1, int(16000 * self.args.audio_chunk_ms / 1000.0))
        buffer = bytearray()
        buffer_start = 0
        cumulative = 0
        chunks = 0
        rate = channels = 0
        for path in files:
            container = av.open(path)
            streams = [s for s in container.streams if s.type == "audio"]
            if not streams:
                container.close()
                continue
            stream = streams[0]
            rate = int(stream.codec_context.sample_rate or 16000)
            channels = int(stream.codec_context.layout.nb_channels or 2)
            chunk_bytes = chunk_frames * channels * 2
            for frame in container.decode(stream):
                pcm = frame.to_ndarray()          # float planar (channels, samples)
                if pcm.ndim == 1:
                    pcm = pcm.reshape(1, -1)
                interleaved = np.clip(pcm.T * 32768.0, -32768, 32767).astype("<i2")
                buffer.extend(interleaved.tobytes())
                cumulative += int(frame.samples)
                while len(buffer) >= chunk_bytes:
                    data = bytes(buffer[:chunk_bytes])
                    del buffer[:chunk_bytes]
                    ts = ts_for_frame(timing, buffer_start, rate)
                    if ts is None:
                        ts = int(self.anchor["boottime_ns"]) + int(
                            buffer_start * 1e9 / rate)
                    self._write_audio_chunk(data, ts)
                    chunks += 1
                    buffer_start += chunk_frames
            container.close()
        if buffer:
            ts = ts_for_frame(timing, buffer_start, rate)
            if ts is None:
                ts = int(self.anchor["boottime_ns"]) + int(buffer_start * 1e9 / rate)
            self._write_audio_chunk(bytes(buffer), ts)
            chunks += 1

        if not rate or not channels:
            self.skipped.append("audio mode 'mp4' but no decodable audio stream")
            return
        meta = AudioInfo()
        meta.channels = channels
        meta.sample_rate = rate
        meta.sample_format = "S16LE"
        meta.bitrate = rate * channels * 16
        meta.coding_format = "AAC (decoded)"
        info_ts = timing[0][1] if timing else int(self.anchor["boottime_ns"])
        self.bag.write("/regoggles/audio/info", meta,
                       "audio_common_msgs/msg/AudioInfo", self._time(info_ts))
        self.counts["audio"] += chunks
        print(f"  mp4 audio: {channels} ch @ {rate} Hz, {cumulative} frames, "
              f"{chunks} chunks")

    def _write_audio_chunk(self, data: bytes, ts_ns: int) -> None:
        from audio_common_msgs.msg import AudioData, AudioDataStamped

        msg = AudioDataStamped()
        msg.header = _header(self._time(ts_ns), f"{self.prefix}_mic")
        msg.audio = AudioData()
        msg.audio.data = data
        self.bag.write("/regoggles/audio/raw", msg,
                       "audio_common_msgs/msg/AudioDataStamped", self._time(ts_ns))


def _segment_index(path: str) -> int:
    stem = os.path.basename(path).rsplit(".", 1)[0]
    tail = stem.rsplit("-", 1)[-1]
    try:
        return int(tail)
    except ValueError:
        return 0


# ── top level ──────────────────────────────────────────────────────────
def convert(args: Args) -> None:
    import json

    if args.sdk_path:
        os.environ.setdefault("REGOGGLES_SDK_PATH", args.sdk_path)

    from regoggles_ros2.device import DeviceClient, DeviceConfig

    sources: list[str] = []
    dev = None
    if args.session:
        dev = DeviceClient(DeviceConfig(host=args.host, port=args.port,
                                        user=args.user))
        dev.connect(sync_time=False)
    for session_id in args.session:
        dest = os.path.join(args.work, session_id)
        print(f"{session_id}: downloading to {dest}")
        download_session(dev, session_id, dest, args.force_download)
        sources.append(dest)
    sources.extend(os.path.abspath(p) for p in args.session_dir)
    if not sources:
        raise SystemExit("give --session <id> and/or --session-dir <dir>")

    if os.path.exists(args.out) and not args.overwrite:
        raise SystemExit(f"{args.out} exists; pass --overwrite to replace it")
    if os.path.exists(args.out):
        import shutil

        shutil.rmtree(args.out)
    parent = os.path.dirname(os.path.abspath(args.out))
    os.makedirs(parent, exist_ok=True)   # rosbag2 creates the bag dir itself

    bag = BagWriter(args.out)
    try:
        for session_dir in sources:
            with open(os.path.join(session_dir, "session.json"),
                      "r", encoding="utf-8") as fh:
                session = json.load(fh)
            print(f"\n{session.get('id', session_dir)}: "
                  f"types={session.get('types')} state={session.get('state')}")
            exporter = Exporter(args, bag, session["anchor"])
            tracks = session.get("tracks", {})

            if args.imu:
                for key in sorted(tracks):
                    if not key.startswith("imu"):
                        continue
                    file = tracks[key].get("file")
                    path = os.path.join(session_dir, file or f"{key}.rgimu")
                    if os.path.exists(path):
                        exporter.write_imu(path)
                    else:
                        exporter.skipped.append(f"{key}: {path} missing")

            if args.video != "none":
                for key in sorted(tracks):
                    if not key.startswith("video"):
                        continue
                    cam = int(key.replace("video", ""))
                    files = [os.path.join(session_dir, f)
                             for f in tracks[key].get("files", [])]
                    files = [f for f in files if os.path.exists(f)]
                    if not files:
                        exporter.skipped.append(f"{key}: no MP4 files")
                        continue
                    timing = os.path.join(
                        session_dir, tracks[key].get("timing") or "")
                    exporter.write_video(cam, files, timing)

            if args.audio and "audio" in tracks:
                exporter.write_audio(tracks["audio"], session_dir, tracks)

            print(f"  -> {exporter.counts['imu']} IMU msgs, "
                  f"{exporter.counts['image']} images, "
                  f"{exporter.counts['audio']} audio chunks")
            for note in exporter.skipped:
                print(f"  skipped: {note}", file=sys.stderr)
    finally:
        bag.close()
    print(f"\nbag written to {os.path.abspath(args.out)}")
    print(f"inspect:  ros2 bag info {args.out}")


def parse_args(argv: list[str]) -> Args:
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--session", action="append", default=[], metavar="ID",
                   help="session id to download from the device (repeatable)")
    p.add_argument("--session-dir", action="append", default=[], metavar="DIR",
                   help="an already-downloaded session directory (repeatable)")
    p.add_argument("--host", default=os.environ.get("REGOGGLES_HOST", "192.168.9.1"))
    p.add_argument("--port", type=int, default=int(os.environ.get("REGOGGLES_PORT", "80")))
    p.add_argument("--user", default="root")
    p.add_argument("--sdk-path", default=os.environ.get("REGOGGLES_SDK_PATH", ""),
                   help="source checkout of packages/regoggles/src (host SDK)")
    p.add_argument("--work", default=os.path.join(tempfile.gettempdir(),
                                                  "regoggles-sessions"),
                   help="download cache (default: %(default)s)")
    p.add_argument("--out", required=True, help="rosbag2 output directory")
    p.add_argument("--overwrite", action="store_true", help="replace --out if it exists")
    p.add_argument("--force-download", action="store_true",
                   help="re-download files already in the cache")
    p.add_argument("--video", choices=("compressed", "raw", "both", "none"),
                   default="compressed")
    p.add_argument("--jpeg-quality", type=int, default=90)
    p.add_argument("--images-every", type=int, default=1,
                   help="keep one out of N decoded frames (default 1)")
    p.add_argument("--no-imu", dest="imu", action="store_false", default=True)
    p.add_argument("--no-audio", dest="audio", action="store_false", default=True)
    p.add_argument("--camera-info", action="append", default=[], metavar="CAM=PATH",
                   help="camera_info YAML, e.g. cam0=/path/cam0.yaml (repeatable)")
    p.add_argument("--frame-prefix", default="regoggles")
    p.add_argument("--time-base", choices=("epoch", "boottime"), default="epoch")
    p.add_argument("--audio-chunk-ms", type=int, default=100)
    return p.parse_args(argv, namespace=Args())


if __name__ == "__main__":
    convert(parse_args(sys.argv[1:]))