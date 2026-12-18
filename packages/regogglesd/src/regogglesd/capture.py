"""regoggles.capture — the capture session composer (gateway-owned).

One capture = one session dir /mnt/UDISK/recordings/<id>/ holding every
track the caller asked for. This object is the only session creator. It
only composes: every track is captured AND written by the daemon that owns
the hardware, nothing on a sensor→file path passes through here.

    video<N>  camerad:       camera.record.start {cams, segment_s, main, dir, audio}
    audio     with video: the same call — audio "mp4" is an AAC track inside
              every MP4, "wav" the 4-slot audio.wav beside them (raw mics);
              audio only: regoggles.audio audio.record.start {dir, enc}
              (enc: the coprocessor's ENC single channel in slot 0 instead
              of the raw mics)
    imu<N>    sensord:       sensor.record.start {id, odr_hz, dir} → imu<N>.rgimu
    tof       tofd:          tof.record.start {dir, arrays, hz} → tof.rgtof (the
              stream is tofd's; exclusive with video1 — same MIPI lane)

This object makes the dir, starts and stops the tracks, writes
session.json (schema 3), watches that every track stays alive and reports
the whole session as `capture.state` events carrying the full
capture.status body (api-conventions §3a).

Every timestamp in a session is CLOCK_BOOTTIME; session.json carries one
anchor (boottime_ns ↔ epoch_ms) so a solver gets wall time. A session that
ends for any reason other than capture.stop or its duration timer is
`interrupted`, with the cause in `error`. One the thermal policy ended
(`reason: "thermal"`) and that was started with `auto_resume` continues,
once the device allows capture again, as a NEW session for the time its
timer had left (`resumed_from` names the one before).

The tracks are the daemons', not this process's: a gateway restart does
not end a session whose tracks are still recording — the new gateway
adopts it (reads its manifest, watches it, closes it like its own). Only
a session that never reached `recording`, or one whose tracks are gone,
is `interrupted` by the startup pass.
"""
from __future__ import annotations

import json
import os
import threading
import time

from . import files
from .thermal import refusal
from .ubus import LocalError

REC_ROOT = files.REC_ROOT
MANIFEST = "session.json"
SCHEMA = 3
TYPES = ("video0", "video1", "audio", "imu0", "imu1", "tof")
TOF_ARRAYS = ("depth", "depth+amp", "all")
TOF_HZ = (1, 60)
AUDIO_MODES = ("wav", "mp4")
VIDEO_KEYS = {"w": (320, 2560), "h": (240, 1536), "fps": (5, 60),
              "bitrate": (200000, 12000000)}      # camerad's own clamps
MP4_SLOTS = (1, 2)                                # TDM slots of the AAC track: L = left, R = right mic
WAV_BYTES_PER_S = 16000 * 4 * 2                   # 16 kHz, 4 slots, S16_LE
WATCH_S = 2.0
# The video track opens first: a camera that has to come up and a muxer
# that starts both load the board for a moment, and
# the IMU tracks should not begin inside that. The duration timer also
# starts with the first video on disk, not with the call.
VIDEO_FIRST_WAIT_S = 12.0                         # first segment on disk
IMU_SETTLE_S = 1.0                                # after it: the muxer burst is over
# auto_resume: at most this many continuations, and only while the device
# cools down within this time — a continuation that fires an hour later,
# into glasses put away, would be a surprise recording
RESUME_MAX = 3
RESUME_WAIT_S = 600.0
LEVEL_NO_CAPTURE = 3                              # sys.thermal: capture refused


class _Cancelled(Exception):
    """capture.stop arrived while the session was still starting."""


def _why(e: BaseException) -> str:
    return f"{type(e).__name__}: {e}"[:200]


def _int_arg(a: dict, name: str, lo: int, hi: int, dflt: int) -> int:
    v = a.get(name)
    if v is None:
        return dflt
    if isinstance(v, bool) or not isinstance(v, int) or not lo <= v <= hi:
        raise LocalError(400, "E_INVAL", f"{name} must be an integer in {lo}..{hi}")
    return v


def _write_json(path: str, m: dict) -> None:
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(m, f, indent=1)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


def _call(gateway, obj: str, method: str, args: dict | None = None):
    """A track daemon's answer; an error names the method it came from."""
    try:
        return gateway.call(obj, method, args or {})
    except Exception as e:
        raise RuntimeError(f"{method}: {_why(e)}") from e


class _Session:
    def __init__(self, sid: str, **kw) -> None:
        self.id = sid
        self.dir = os.path.join(REC_ROOT, sid)
        self.state = "starting"
        self.t_start = 0
        self.t_rec = 0                 # first data on disk: the duration timer starts here
        self.t_end = 0
        self.error = ""
        self.reason = ""               # what interrupted the session
        self.ended_by = ""             # a device policy that ended it ("thermal")
        self.auto_resume = False       # continue as a new session after a thermal stop
        self.resumed_from = ""         # the session this one continues
        self.resumes = 0               # continuations before this one
        self.cancel_resume = None      # set: the pending continuation is dropped
        self.stop_requested = False
        self.imus: dict = {}           # imu<N> → what sensor.record reported
        self.tof: dict = {}            # what tof.record.start reported (session_id once started)
        self.tof_hz: int = 30
        self.tof_arrays: str = "depth+amp"
        self.video_cams: list = []
        self.video_info: dict = {}     # video<N> → {w,h,fps,bitrate}
        self.audio_only = False
        self.audio_enc: bool = False   # audio-only track: ENC single channel
        self.audio_mics: list = [0, 1, 2]   # audio track: 0 left, 1 right, 2 middle mic
        self.audio_gain_db: int = 0    # audio track: record gain
        self.audio_sel_given: bool = False  # the caller chose them: passed on as asked
        self.wake = threading.Event()
        self.__dict__.update(kw)


class Capture:
    """capture.start / stop / status + the session worker."""

    def __init__(self, gateway, imu_live, thermal) -> None:
        self._gw = gateway
        self._imu_live = imu_live            # the console's live view holds leases too
        self._thermal = thermal              # the policy's level, as this process sees it
        self._lock = threading.Lock()
        self._s: _Session | None = None
        self._last: dict = {"active": False, "state": "idle"}
        self._resume: dict | None = None     # a thermal-stopped session waiting to continue
        self._thermal_ev = threading.Event()

    # ── API ──────────────────────────────────────────────────────────

    def start(self, a: dict) -> dict:
        opts = self._validate(a)
        msg, extra = refusal("regoggles.capture", "capture.start", 409, self._thermal)
        if extra:
            # the policy forbids capture: say so in words, the daemon has none
            raise LocalError(409, "E_STATE", msg, extra)
        s = self._spawn(opts)
        return {"accepted": True, "id": s.id, "dir": s.dir, "types": list(s.types)}

    def stop(self, a: dict) -> dict:
        with self._lock:
            s = self._s
            pend = self._resume
        if s is None and pend is None:
            raise LocalError(404, "E_NOENT", "no capture in progress")
        if s is not None:
            s.stop_requested = True
            s.wake.set()
        if pend is not None:
            self._drop_resume()              # no continuation either
        return {"accepted": True, "id": s.id if s is not None else pend["id"]}

    def _drop_resume(self) -> None:
        """capture.stop, or a client's own capture, drops a pending
        continuation (called with the lock held)."""
        pend = self._resume
        if pend is not None:
            pend["cancel"].set()
            self._thermal_ev.set()           # the waiter sees the cancel the moment it wakes

    def status(self, a: dict) -> dict:
        with self._lock:
            s = self._s
            if s is None:
                return dict(self._last)
        return self._body(s)

    def on_event(self, name, data=None) -> None:
        """Track daemons announce their own transitions (camera.record.*,
        camera.state, audio.state, sys.thermal): the worker looks as soon
        as one lands."""
        name = str(name)
        if name == "sys.thermal":
            self._thermal_ev.set()
        with self._lock:
            s = self._s
        if s is not None and name.startswith(("camera.record.", "camera.state",
                                              "audio.state", "sys.thermal")):
            s.wake.set()

    def _alive(self) -> dict:
        """What the track daemons are recording right now."""
        live = {"video": None, "audio_dir": None, "imus": {}, "tof": {}}
        try:
            rec = self._gw.call("regoggles.camera", "camera.status", {}).get("record")
            if isinstance(rec, dict):
                live["video"] = str(rec.get("id", ""))
        except Exception:
            pass
        try:
            aud = self._gw.call("regoggles.audio", "audio.status", {})
            if aud.get("recording"):
                live["audio_dir"] = str(aud.get("rec_dir", ""))
        except Exception:
            pass
        try:
            for rec in self._gw.call("regoggles.sensor", "sensor.record.status", {}).get("recordings", []):
                live["imus"][int(rec.get("id", -1))] = rec
        except Exception:
            pass
        try:
            live["tof"] = self._gw.call("regoggles.tof", "tof.record.status", {}) or {}
        except Exception:
            pass
        return live

    def _stop_orphans(self, s: _Session | None) -> None:
        """Stop every recording track that is not the adopted session's."""
        try:
            st = self._gw.call("regoggles.camera", "camera.status", {})
            if isinstance(st.get("record"), dict) and not (s and s.video_cams):
                self._gw.call("regoggles.camera", "camera.record.stop", {})
        except Exception:
            pass
        try:
            aud = self._gw.call("regoggles.audio", "audio.status", {})
            if aud.get("recording") and not (s and s.audio_only):
                self._gw.call("regoggles.audio", "audio.record.stop", {})
        except Exception:
            pass
        for imu, rec in self._alive()["imus"].items():
            if s and f"imu{imu}" in s.imus:
                continue
            try:
                self._gw.call("regoggles.sensor", "sensor.record.stop", {"id": imu})
            except Exception:
                pass
        try:
            if self._alive()["tof"].get("active") and not (s and s.tof):
                self._gw.call("regoggles.tof", "tof.record.stop", {})
        except Exception:
            pass

    def _adoptable(self, m: dict, live: dict) -> bool:
        """A recording session is alive when every kind of track it asked
        for is still recording for it."""
        types = m.get("types") or []
        cams = [t for t in types if t.startswith("video")]
        if cams and live["video"] != m.get("id"):
            return False
        if "audio" in types and not cams and live["audio_dir"] != m.get("dir"):
            return False
        imus = [int(t[3:]) for t in types if t.startswith("imu")]
        if not all(i in live["imus"] for i in imus):
            return False
        if "tof" in types and not live["tof"].get("active"):
            return False
        return True

    def sweep(self) -> None:
        """Startup pass over what a previous gateway left: a session still
        recording with its tracks alive is adopted; everything else is
        over (interrupted, orphan tracks stopped)."""
        dirs = []
        try:
            if os.path.isdir(REC_ROOT):
                dirs = [e.path for e in os.scandir(REC_ROOT) if e.is_dir(follow_symlinks=False)]
        except OSError:
            pass
        if not dirs:
            return
        live = self._alive()
        adopted = None
        # newest first: with orphaned tracks around it is the one to adopt
        def started(d):
            return ((files._read_manifest(d) or {}).get("t_start_ms", 0))
        for d in sorted(dirs, key=started, reverse=True):
            with self._lock:
                cur = self._s
            if cur is not None and cur.dir == d:
                continue                       # a session started after us
            m = files._read_manifest(d)
            if m.get("state") not in ("starting", "recording"):
                continue
            if m.get("state") == "recording" and adopted is None and self._adoptable(m, live):
                adopted = self._adopt(d, m, live)
                continue
            self._interrupt(d)
        self._stop_orphans(adopted)
        if adopted is not None:
            with self._lock:
                self._s = adopted
            self._publish(adopted)
            threading.Thread(target=self._watch, args=(adopted,), daemon=True,
                             name="capture").start()

    def _adopt(self, d: str, m: dict, live: dict) -> _Session:
        types = list(m.get("types") or [])
        cams = [int(t[5:]) for t in types if t.startswith("video")]
        s = _Session(m.get("id") or os.path.basename(d), types=types,
                     segment_s=m.get("segment_s", 0), duration_s=m.get("duration_s", 0),
                     imu_odr=m.get("imu_odr", 120),
                     tof_hz=m.get("tof_hz", 30), tof_arrays=m.get("tof_arrays", "depth+amp"),
                     audio_mode=m.get("audio_mode", "mp4" if cams else "wav"),
                     audio_enc=bool(m.get("audio_enc", False)),
                     audio_mics=list(m.get("audio_mics") or [0, 1, 2]),
                     audio_gain_db=m.get("audio_gain_db", 0),
                     video=m.get("video", {}), boot_seq=m.get("boot_seq", 0),
                     anchor=m.get("anchor", {}),
                     auto_resume=bool(m.get("auto_resume", False)),
                     resumed_from=m.get("resumed_from", ""))
        s.dir = d
        s.state = "recording"
        s.t_start = m.get("t_start_ms", 0) / 1000 or time.time()
        s.t_rec = s.t_start                   # the duration counts from the session start
        s.video_cams = cams
        s.audio_only = not cams and "audio" in types
        s.video_info = {k: {x: v[x] for x in ("w", "h", "fps", "bitrate") if x in v}
                        for k, v in (m.get("tracks") or {}).items() if k.startswith("video")}
        for t in types:
            if t.startswith("imu"):
                rec = live["imus"].get(int(t[3:]), {})
                s.imus[t] = {"session_id": True, "file": rec.get("file") or f"{t}.rgimu",
                             "rows": rec.get("rows", 0), "blocks": rec.get("blocks", 0),
                             "bytes": rec.get("bytes", 0)}
        if "tof" in types and live["tof"].get("active"):
            s.tof = {"session_id": True, "file": "tof.rgtof",
                     "frames": live["tof"].get("frames", 0), "bytes": live["tof"].get("bytes", 0)}
        s.adopted = True
        return s

    # ── argument checking ───────────────────────────────────────────

    def _validate(self, a: dict) -> dict:
        raw = a.get("types")
        if not isinstance(raw, list) or not raw:
            raise LocalError(400, "E_INVAL", "types must be a non-empty array")
        types: list = []
        for t in raw:
            if not isinstance(t, str) or t not in TYPES:
                raise LocalError(400, "E_INVAL", f"unknown type: {t!r} (one of {', '.join(TYPES)})")
            if t not in types:
                types.append(t)
        video = a.get("video")
        if video is None:
            video = {}
        if not isinstance(video, dict):
            raise LocalError(400, "E_INVAL", "video must be an object")
        for k, v in video.items():
            if k not in VIDEO_KEYS or isinstance(v, bool) or not isinstance(v, int) \
                    or not VIDEO_KEYS[k][0] <= v <= VIDEO_KEYS[k][1]:
                lo, hi = VIDEO_KEYS.get(k, ("", ""))
                raise LocalError(400, "E_INVAL", f"video.{k} must be an integer in {lo}..{hi}")
        cams = [int(t[5:]) for t in types if t.startswith("video")]
        imus = [int(t[3:]) for t in types if t.startswith("imu")]
        if video and not cams:
            raise LocalError(400, "E_INVAL", "video given without a video track")
        mode = a.get("audio_mode") or ("mp4" if cams else "wav")
        if mode not in AUDIO_MODES:
            raise LocalError(400, "E_INVAL", f"audio_mode must be one of {', '.join(AUDIO_MODES)}")
        if "audio" not in types and a.get("audio_mode") is not None:
            raise LocalError(400, "E_INVAL", "audio_mode given without the audio type")
        if mode == "mp4" and not cams:
            raise LocalError(400, "E_INVAL", "audio_mode mp4 needs a video track")
        enc = a.get("enc", False)
        if not isinstance(enc, bool):
            raise LocalError(400, "E_INVAL", "enc must be a boolean")
        if a.get("enc") is not None and "audio" not in types:
            raise LocalError(400, "E_INVAL", "enc given without the audio type")
        if enc and cams:
            # media-pipeline's merged track is the raw stereo pair and finds the
            # slot rotation by the one silent slot: ENC's single channel breaks both
            raise LocalError(400, "E_INVAL", "enc needs an audio-only session")
        mics = a.get("audio_mics")
        gain_given = a.get("audio_gain_db") is not None
        gain = _int_arg(a, "audio_gain_db", -30, 30, 0)
        sel_given = mics is not None or gain_given
        if sel_given and "audio" not in types:
            raise LocalError(400, "E_INVAL", "audio_mics / audio_gain_db given without the audio type")
        if mics is None:
            mics = [0, 1, 2]
        elif (not isinstance(mics, list) or not mics or enc
              or any(isinstance(x, bool) or not isinstance(x, int) or not 0 <= x <= 2 for x in mics)
              or len(set(mics)) != len(mics)):
            raise LocalError(400, "E_INVAL",
                             "audio_mics must be distinct mic ids 0..2 (raw audio only)")
        resume = a.get("auto_resume", False)
        if not isinstance(resume, bool):
            raise LocalError(400, "E_INVAL", "auto_resume must be a boolean")
        if cams:
            present = {c.get("id") for c in self._gw.call("regoggles.camera", "camera.list", {})
                       .get("cameras", []) if c.get("present")}
            missing = [c for c in cams if c not in present]
            if missing:
                raise LocalError(404, "E_NOENT", f"camera not present: {missing[0]}")
        if imus:
            present = {s.get("id") for s in self._gw.call("regoggles.sensor", "sensor.list", {})
                       .get("sensors", []) if s.get("type") == "imu"}
            missing = [i for i in imus if i not in present]
            if missing:
                raise LocalError(404, "E_NOENT", f"IMU not present: {missing[0]}")
        tof_arrays = a.get("tof_arrays") or "depth+amp"
        if "tof" in types:
            # the ToF sits behind the camera-2 MIPI mux: one lane, one source
            if "video1" in types:
                raise LocalError(409, "E_STATE", "tof and video1 share the MIPI lane: record one or the other")
            st = self._gw.call("regoggles.tof", "tof.status", {})
            if not st.get("present"):
                raise LocalError(404, "E_NOENT", "ToF not present")
            if st.get("state") not in ("idle", "streaming"):
                raise LocalError(409, "E_STATE", f"ToF is {st.get('state')}")
        elif a.get("tof_arrays") is not None or a.get("tof_hz") is not None:
            raise LocalError(400, "E_INVAL", "tof_hz/tof_arrays given without the tof type")
        if tof_arrays not in TOF_ARRAYS:
            raise LocalError(400, "E_INVAL", f"tof_arrays must be one of {', '.join(TOF_ARRAYS)}")
        return {"types": types, "segment_s": _int_arg(a, "segment_s", 0, 86400, 60),
                "duration_s": _int_arg(a, "duration_s", 0, 86400, 0),
                "imu_odr": _int_arg(a, "imu_odr", 1, 960, 120),
                "tof_hz": _int_arg(a, "tof_hz", TOF_HZ[0], TOF_HZ[1], 30),
                "tof_arrays": tof_arrays,
                "audio_mode": mode, "audio_enc": enc, "video": dict(video),
                "audio_mics": list(mics), "audio_gain_db": gain,
                "audio_sel_given": sel_given, "auto_resume": resume}

    # ── starting a session ──────────────────────────────────────────

    def _spawn(self, opts: dict, **extra) -> _Session:
        """One session at a time; a client's capture takes the place of a
        continuation that was still waiting for a cooler device."""
        free_mb = files._space()[1]
        if 0 <= free_mb < files.reserve_mb():
            raise LocalError(409, "E_STATE",
                             f"storage low: {free_mb} MB free (need >= {files.reserve_mb()} MB)",
                             extra={"reason": "storage_full"})
        sid, boot_seq = self._new_id()
        s = _Session(sid, **opts, boot_seq=boot_seq,
                     anchor={"boottime_ns": time.clock_gettime_ns(time.CLOCK_BOOTTIME),
                             "epoch_ms": time.time_ns() // 10**6}, **extra)
        with self._lock:
            if self._s is not None:
                raise LocalError(409, "E_STATE", "a capture is in progress: " + self._s.id)
            self._s = s
            self._drop_resume()
        threading.Thread(target=self._run, args=(s,), daemon=True,
                         name="capture").start()
        return s

    def _new_id(self) -> tuple[str, int]:
        """Wall-clock id when the clock was ever set, else boot_seq + uptime."""
        try:
            info = self._gw.call("regoggles.system", "sys.info", {})
        except Exception:
            info = {}
        boot_seq = int(info.get("boot_seq", 0))
        valid = bool(info.get("clock_valid")) and time.time() > 1e9
        for _ in range(5):
            if valid:
                rid = time.strftime("%Y%m%d-%H%M%S")
            else:
                with open("/proc/uptime") as f:
                    rid = f"_b{boot_seq}-{int(float(f.read().split()[0]))}s"
            if not os.path.exists(os.path.join(REC_ROOT, rid)):
                return rid, boot_seq
            time.sleep(1.05)              # that second is taken
        raise LocalError(409, "E_STATE", "cannot allocate a session id")

    # ── worker ──────────────────────────────────────────────────────

    def _run(self, s: _Session) -> None:
        try:
            self._session(s)
        finally:
            with self._lock:
                self._s = None          # whatever went wrong, the next capture can start
        if s.cancel_resume is not None:
            self._continue(s)

    def _watch(self, s: _Session) -> None:
        """An adopted session: the tracks are already recording."""
        try:
            self._monitor(s)
        except Exception as e:
            s.error = s.error or _why(e)
        finally:
            with self._lock:
                self._s = None
        self._finish(s)
        if s.cancel_resume is not None:
            self._continue(s)

    def _session(self, s: _Session) -> None:
        try:
            os.mkdir(s.dir, 0o755)
            s.t_start = time.time()
            self._manifest(s, final=False)
            self._start(s)
            s.state = "recording"
            if not s.video_cams:
                s.t_rec = time.time()
            self._manifest(s, final=False)
            self._publish(s)
            self._monitor(s)
        except _Cancelled:
            s.state = "closed"
        except Exception as e:
            s.error = s.error or _why(e)
        self._finish(s)

    @staticmethod
    def _time_left(s: _Session) -> float:
        """Seconds the duration timer had left when the session ended
        (inf without a timer)."""
        if s.duration_s and s.t_rec:
            return s.duration_s - (s.t_end - s.t_rec)
        return float("inf")

    def _finish(self, s: _Session) -> None:
        s.t_end = time.time()
        if s.reason and s.state == "recording":
            s.error = s.reason          # the cause outranks whatever stopping reports
        try:
            self._stop(s)
        except Exception as e:
            s.error = s.error or _why(e)
        timed = s.duration_s and s.t_rec and time.time() - s.t_rec >= s.duration_s
        if s.state == "closed":
            pass                         # stopped while starting: nothing was lost
        elif s.state == "recording" and not s.reason and (s.stop_requested or timed):
            s.state = "closed"
        else:
            s.state = "interrupted"
            if not s.stop_requested and not timed \
                    and self._thermal.level() >= LEVEL_NO_CAPTURE:
                # it ended, or never started, while the policy forbids capture
                s.ended_by = "thermal"
                s.error = ("stopped by the thermal policy: the device is too hot (%s)"
                           % self._thermal.describe())
            s.error = s.error or s.reason or "stopped before recording"
        try:
            self._manifest(s, final=True)
            body = self._body(s)
            body["active"] = False
        except Exception as e:          # no flash left: the event still says what happened
            s.error = s.error or _why(e)
            body = {"active": False, "state": s.state, "id": s.id, "dir": s.dir,
                    "types": list(s.types), "error": s.error}
        if s.ended_by == "thermal" and s.auto_resume and s.resumes < RESUME_MAX \
                and self._time_left(s) >= 1.0:
            # announced before the event leaves: a capture.stop that answers
            # it always finds the pending continuation
            body["resume"] = "waiting"
            s.cancel_resume = threading.Event()
            with self._lock:
                self._resume = {"id": s.id, "cancel": s.cancel_resume}
        with self._lock:
            self._last = body
        self._emit(body)

    # ── auto_resume: on as a new session once the device allows capture ──

    def _continue(self, s: _Session) -> None:
        if self._await_cooler(s.cancel_resume) and not self._taken():
            try:
                s2 = self._spawn(self._carry(s), resumed_from=s.id, resumes=s.resumes + 1)
            except LocalError as e:
                print("capture: %s not continued: %s" % (s.id, e), flush=True)
            else:
                self._link(s, s2)
                return
        self._resume_over()

    def _await_cooler(self, cancel: threading.Event) -> bool:
        """True once the policy allows capture again; False when cancelled
        or the device did not cool down in time."""
        deadline = time.monotonic() + RESUME_WAIT_S
        self._thermal_ev.clear()
        while not cancel.is_set():
            if self._thermal.level() < LEVEL_NO_CAPTURE:
                return True
            left = deadline - time.monotonic()
            if left <= 0:
                print("capture: continuation dropped: not cool enough after %.0f s"
                      % RESUME_WAIT_S, flush=True)
                return False
            self._thermal_ev.wait(min(left, 5.0))     # 5 s: an event may be lost
            self._thermal_ev.clear()
        return False

    def _taken(self) -> bool:
        """Take the pending continuation off the table; True when another
        capture is live meanwhile."""
        with self._lock:
            self._resume = None
            return self._s is not None

    def _carry(self, s: _Session) -> dict:
        """What the continuation records: the same tracks, for the time the
        timer had left."""
        # stopped before its first frame, the timer had not started: the
        # whole duration is left
        left = self._time_left(s)
        return {"types": list(s.types), "segment_s": s.segment_s,
                "duration_s": int(left) if s.duration_s and left != float("inf")
                else (s.duration_s or 0),
                "imu_odr": s.imu_odr, "tof_hz": s.tof_hz, "tof_arrays": s.tof_arrays,
                "audio_mode": s.audio_mode, "audio_enc": s.audio_enc,
                "video": dict(s.video), "auto_resume": s.auto_resume,
                **({"audio_mics": list(s.audio_mics), "audio_gain_db": s.audio_gain_db}
                   if s.audio_sel_given else {})}

    @staticmethod
    def _link(s: _Session, s2: _Session) -> None:
        """The ended session's manifest names its continuation."""
        path = os.path.join(s.dir, MANIFEST)
        try:
            with open(path, encoding="utf-8") as f:
                m = json.load(f)
            m["resumed_as"] = s2.id
            _write_json(path, m)
        except (OSError, ValueError):
            pass

    def _resume_over(self) -> None:
        """The continuation that was announced as waiting will not happen."""
        with self._lock:
            self._resume = None
            if self._s is not None or self._last.get("resume") != "waiting":
                return                  # another capture's news is the news
            self._last = {**self._last, "resume": "cancelled"}
            body = dict(self._last)
        self._emit(body)

    def _start(self, s: _Session) -> None:
        cams = [int(t[5:]) for t in s.types if t.startswith("video")]
        if cams:
            args = {"cams": cams, "segment_s": s.segment_s, "dir": s.dir}
            if s.video:
                args["main"] = s.video
            if "audio" in s.types:
                args["audio"] = s.audio_mode
                if s.audio_sel_given:
                    args["mics"] = list(s.audio_mics)
                    args["gain_db"] = s.audio_gain_db
            _call(self._gw, "regoggles.camera", "camera.record.start", args)
            s.video_cams = cams
            try:
                st = self._gw.call("regoggles.camera", "camera.status", {})
                for c in st.get("cams", []):
                    if c.get("main") and f"video{c.get('id')}" in s.types:
                        s.video_info[f"video{c['id']}"] = dict(c["main"])
            except Exception:
                pass
            self._wait_video(s)
        elif "audio" in s.types:
            sel = {"mics": list(s.audio_mics), "gain_db": s.audio_gain_db} \
                if s.audio_sel_given and not s.audio_enc else {}
            _call(self._gw, "regoggles.audio", "audio.record.start",
                  {"dir": s.dir, "enc": s.audio_enc, **sel})
            s.audio_only = True
        for t in s.types:
            if t.startswith("imu"):
                imu = int(t[3:])
                # the console's live view must let go of the lease first
                self._imu_live.stop(imu)
                s.imus[t] = _call(self._gw, "regoggles.sensor", "sensor.record.start",
                                  {"id": imu, "odr_hz": s.imu_odr, "dir": s.dir})
        if "tof" in s.types:
            # tofd starts the stream itself and stops it again at record.stop
            s.tof = _call(self._gw, "regoggles.tof", "tof.record.start",
                          {"dir": s.dir, "arrays": s.tof_arrays, "hz": s.tof_hz})
            s.tof["session_id"] = True

    def _wait_video(self, s: _Session) -> None:
        """Until the first video is on disk (the duration timer starts
        there), then one more second before anything else starts."""
        deadline = time.monotonic() + VIDEO_FIRST_WAIT_S
        while time.monotonic() < deadline:
            if s.stop_requested:
                raise _Cancelled()
            why = self._track_check(s)
            if why:
                raise RuntimeError(why)
            if self._video_bytes(s):
                s.t_rec = time.time()
                time.sleep(IMU_SETTLE_S)
                return
            time.sleep(0.25)

    def _monitor(self, s: _Session) -> None:
        beat = time.monotonic() + 60
        while not s.stop_requested:
            s.wake.wait(WATCH_S)
            s.wake.clear()
            if time.monotonic() > beat:
                # a session running long (bench aid: shows the loop is alive)
                beat = time.monotonic() + 60
                print("capture: %s still %s after %.0f s (timer %s s, tracks %s)" % (
                    s.id, s.state, time.time() - s.t_start,
                    s.duration_s or "off", ",".join(s.types)), flush=True)
            if s.stop_requested:
                return
            if self._thermal.level() >= LEVEL_NO_CAPTURE:
                return                  # the policy ends the session (why is settled in _finish)
            free_mb = files._space()[1]
            if 0 <= free_mb < files.stop_mb():
                s.ended_by = "storage_full"
                s.reason = f"storage full: {free_mb} MB free (stop floor {files.stop_mb()} MB)"
                return
            if s.video_cams and not s.t_rec and self._video_bytes(s):
                s.t_rec = time.time()    # the camera bring-up is over: frames are on disk
            if s.duration_s and s.t_rec and time.time() - s.t_rec >= s.duration_s:
                s.stop_requested = True
                return
            s.reason = self._track_check(s)
            if s.reason:
                return
            # the audio capture dying under a video session is a defect,
            # not the end of the session: name it, keep recording
            marker = os.path.join(s.dir, "audio.error")
            if "audio" in s.types and not s.audio_only and not s.error \
                    and os.path.isfile(marker):
                try:
                    with open(marker, encoding="utf-8", errors="replace") as f:
                        s.error = "audio: " + f.read(160).strip()
                except OSError:
                    pass
                self._publish(s)

    def _video_bytes(self, s: _Session) -> int:
        """Video on disk so far; a segment counts while it is still .part."""
        total = 0
        try:
            for e in os.scandir(s.dir):
                if e.is_file(follow_symlinks=False) and e.name[:3] == "cam" \
                        and e.name[3:4].isdigit() and int(e.name[3]) in s.video_cams \
                        and e.name.endswith((".mp4", ".mp4.part")):
                    total += e.stat(follow_symlinks=False).st_size
        except OSError:
            pass
        return total

    def _track_check(self, s: _Session) -> str:
        if s.video_cams:
            try:
                st = self._gw.call("regoggles.camera", "camera.status", {})
            except Exception as e:
                return "camera.status failed: " + _why(e)
            rec = st.get("record")
            if not isinstance(rec, dict):
                return "video track ended"
            if rec.get("id") != s.id:
                return f"video track replaced by {rec.get('id')}"
        elif s.audio_only:
            try:
                st = self._gw.call("regoggles.audio", "audio.status", {})
            except Exception as e:
                return "audio.status failed: " + _why(e)
            if not st.get("recording"):
                return "audio track ended" + (f": {st['error']}" if st.get("error") else "")
        if s.imus:
            try:
                live = {r.get("id") for r in self._gw.call("regoggles.sensor",
                                                           "sensor.record.status", {})
                        .get("recordings", [])}
            except Exception as e:
                return "sensor.record.status failed: " + _why(e)
            for t, info in s.imus.items():
                if info.get("session_id") and int(t[3:]) not in live:
                    return f"{t} track ended" + (f": {info['error']}" if info.get("error") else "")
        if s.tof.get("session_id"):
            try:
                st = self._gw.call("regoggles.tof", "tof.record.status", {})
            except Exception as e:
                return "tof.record.status failed: " + _why(e)
            if not st.get("active"):
                return "tof track ended"
        return ""

    def _stop(self, s: _Session) -> None:
        if s.video_cams:
            try:
                self._gw.call("regoggles.camera", "camera.record.stop", {})
            except Exception as e:
                self._note_stop(s, "camera.record.stop", e)
        if s.audio_only:
            try:
                self._gw.call("regoggles.audio", "audio.record.stop", {})
            except Exception as e:
                self._note_stop(s, "audio.record.stop", e)
        for t, info in s.imus.items():
            if not info.get("session_id"):
                continue               # never started: the failure is already in error
            try:
                info.update(self._gw.call("regoggles.sensor", "sensor.record.stop",
                                          {"id": int(t[3:])}))
            except Exception as e:
                self._note_stop(s, t, e)
                if "NOT_FOUND" not in _why(e):
                    info["error"] = _why(e)
            if info.get("error"):
                s.error = s.error or f"{t}: {info['error']}"
        if s.tof.get("session_id"):
            try:
                s.tof.update(self._gw.call("regoggles.tof", "tof.record.stop", {}))
            except Exception as e:
                self._note_stop(s, "tof.record.stop", e)
                s.tof["error"] = _why(e)

    @staticmethod
    def _note_stop(s: _Session, what: str, e: Exception) -> None:
        """A track that is already gone (it died, or its daemon restarted)
        answers NOT_FOUND to its stop: nothing to report, the cause is on
        record already."""
        if "NOT_FOUND" not in _why(e):
            s.error = s.error or f"{what}: {_why(e)}"

    def _interrupt(self, d: str) -> None:
        path = os.path.join(d, MANIFEST)
        try:
            with open(path, encoding="utf-8") as f:
                m = json.load(f)
        except (OSError, ValueError):
            return
        if m.get("state") not in ("starting", "recording"):
            return
        try:
            t_end = max(e.stat(follow_symlinks=False).st_mtime for e in os.scandir(d))
        except (OSError, ValueError):
            t_end = time.time()
        m["state"] = "interrupted"
        m["t_end_ms"] = int(t_end * 1000)
        start_ms = m.get("t_start_ms") or int(m.get("t_start", t_end) * 1000)
        m["elapsed_s"] = max(0, int(t_end - start_ms / 1000))
        m["error"] = "gateway restarted during the session"
        try:
            _write_json(path, m)
        except OSError:
            pass

    # ── manifest / status / events ──────────────────────────────────

    def _manifest(self, s: _Session, final: bool) -> None:
        m = {"schema": SCHEMA, "id": s.id, "dir": s.dir, "state": s.state,
             "types": list(s.types), "segment_s": s.segment_s,
             "duration_s": s.duration_s, "t_start_ms": int(s.t_start * 1000),
             "boot_seq": s.boot_seq, "anchor": s.anchor}
        if "audio" in s.types:
            m["audio_mode"] = s.audio_mode
            m["audio_enc"] = s.audio_enc
            m["audio_mics"] = list(s.audio_mics)
            m["audio_gain_db"] = s.audio_gain_db
        if s.imus:
            m["imu_odr"] = s.imu_odr
        if "tof" in s.types:
            m["tof_hz"] = s.tof_hz
            m["tof_arrays"] = s.tof_arrays
        if s.video:
            m["video"] = s.video
        if s.auto_resume:
            m["auto_resume"] = True
        if s.resumed_from:
            m["resumed_from"] = s.resumed_from
        if s.ended_by:
            m["reason"] = s.ended_by
        tracks = self._tracks(s)
        if final:
            m["t_end_ms"] = int(s.t_end * 1000)
            m["elapsed_s"] = max(0, int(s.t_end - s.t_start))
            fl = files.session_files(s.dir)
            m["files"] = fl
            m["total_bytes"] = sum(f["size"] for f in fl)
        m["tracks"] = tracks
        if s.error:
            m["error"] = s.error
        _write_json(os.path.join(s.dir, MANIFEST), m)

    def _tracks(self, s: _Session) -> dict:
        tracks = {}
        fl = files.session_files(s.dir)
        for cam in s.video_cams:
            k = f"video{cam}"
            mp4 = [f for f in fl if f["kind"] == "video" and f["name"].startswith(f"cam{cam}-")]
            info = dict(s.video_info.get(k, {}))
            info.update({"files": [f["name"] for f in mp4],
                         "timing": f"cam{cam}-{os.path.splitext(mp4[0]['name'])[0].split('-')[1]}.timing"
                         if mp4 else "", "bytes": sum(f["size"] for f in mp4)})
            if "audio" in s.types and s.audio_mode == "mp4":
                info["audio"] = "aac"
            tracks[k] = info
        if "audio" in s.types:
            if s.audio_mode == "wav":
                b = sum(f["size"] for f in fl if f["name"] == "audio.wav")
                tracks["audio"] = {"mode": "wav", "file": "audio.wav", "bytes": b,
                                    "seconds": round(max(0, b - 44) / WAV_BYTES_PER_S, 2),
                                    "rate": 16000, "channels": 4, "bits": 16,
                                    "timing": "audio.timing"}
            else:
                tracks["audio"] = {"mode": "mp4", "in": "video", "rate": 16000,
                                    "channels": 2, "slots": list(MP4_SLOTS),
                                    "timing": "audio.timing"}
        if s.imus:
            live = {}
            try:                       # counters while sensord is still writing
                live = {r.get("id"): r for r in self._gw.call("regoggles.sensor",
                                                              "sensor.record.status", {})
                        .get("recordings", [])}
            except Exception:
                pass
            for t, info in s.imus.items():
                cur = dict(live.get(int(t[3:]), {}))       # counters while recording
                cur.pop("id", None)
                if not cur:                                # after the stop reply
                    cur = {k: info[k] for k in ("rows", "blocks", "bytes") if k in info}
                tracks[t] = {**cur, "file": info.get("file") or f"{t}.rgimu",
                              "odr": s.imu_odr, "format": "rgimu1"}
                if info.get("error"):
                    tracks[t]["error"] = info["error"]
        if s.tof:
            cur = {}
            try:                       # counters while tofd is still writing
                cur = self._gw.call("regoggles.tof", "tof.record.status", {}) or {}
            except Exception:
                pass
            tracks["tof"] = {"file": "tof.rgtof", "format": "rgtof1", "zw": 54, "zh": 42,
                             "hz": s.tof_hz, "arrays": s.tof_arrays,
                             "frames": cur.get("frames", s.tof.get("frames", 0)),
                             "bytes": cur.get("bytes", s.tof.get("bytes", 0))}
            if s.tof.get("error"):
                tracks["tof"]["error"] = s.tof["error"]
        return tracks

    def _body(self, s: _Session) -> dict:
        out = {"active": s.state in ("starting", "recording"), "state": s.state, "id": s.id,
               "dir": s.dir, "types": list(s.types), "segment_s": s.segment_s,
               "duration_s": s.duration_s, "t_start_ms": int(s.t_start * 1000),
               "boot_seq": s.boot_seq, "anchor": s.anchor,
               "elapsed_s": round((s.t_end or time.time()) - s.t_start, 1),
               "tracks": self._tracks(s)}
        if "audio" in s.types:
            out["audio_mode"] = s.audio_mode
            out["audio_enc"] = s.audio_enc
            out["audio_mics"] = list(s.audio_mics)
            out["audio_gain_db"] = s.audio_gain_db
        if s.imus:
            out["imu_odr"] = s.imu_odr
        if "tof" in s.types:
            out["tof_hz"] = s.tof_hz
            out["tof_arrays"] = s.tof_arrays
        if s.auto_resume:
            out["auto_resume"] = True
        if s.resumed_from:
            out["resumed_from"] = s.resumed_from
        if s.ended_by:
            out["reason"] = s.ended_by
        if s.video_cams:                  # pictures flowing, from media-pipeline's counters
            try:
                for c in self._gw.call("regoggles.camera", "camera.status", {}).get("cams", []):
                    k = f"video{c.get('id')}"
                    if k in out["tracks"] and "frames" in c:
                        out["tracks"][k]["frames"] = c["frames"]
            except Exception:
                pass
        if s.error:
            out["error"] = s.error
        return out

    def _publish(self, s: _Session) -> None:
        self._emit(self._body(s))

    def _emit(self, body: dict) -> None:
        try:
            self._gw.send_event("capture.state", body)
        except Exception:
            pass                      # status still answers; the next event carries it
