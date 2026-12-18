#!/usr/bin/env python3
"""Microphone selection, record gain and volume against the real glasses.

Runs where the glasses are reachable over HTTP (the jump host):

  python3 audio-sel-check.py --host 192.168.9.1          (RG_PW = the root password)

Everything goes through POST /v1/call; the download route is the only REST
used:
  audio.status carries the mic catalogue, the selection of the last
  recording and the capability bits → volume get / set, out of range,
  nothing to set → capture sessions with audio_mics / audio_gain_db: the
  WAV carries signal in the selected slots only and digital zero in the
  others; the gain moves a tone from the speaker by the asked dB → the
  primitive's own mics / gain_db arguments and its refusals → a video
  session (AAC track) with a selection, then a second one in the same
  media process: its capture has to come back.
Exit code 0 iff every check passed.
"""
import argparse
import http.client
import json
import math
import os
import struct
import sys
import time


RESULTS = []


def make_tone(rate, hz, secs, amp=12000):
    frames = b"".join(struct.pack("<h", int(amp * math.sin(2 * math.pi * hz * i / rate)))
                      for i in range(int(rate * secs)))
    hdr = struct.pack("<4sI4s4sIHHIIHH4sI", b"RIFF", 36 + len(frames), b"WAVE", b"fmt ", 16, 1, 1,
                      rate, rate * 2, 2, 16, b"data", len(frames))
    return hdr + frames


def slots(wav):
    """the samples of the 4 slots after the first 0.5 s"""
    ch = struct.unpack("<H", wav[22:24])[0]
    n = (len(wav) - 44) // (ch * 2)
    pcm = struct.unpack("<%dh" % (n * ch), wav[44:44 + n * ch * 2])
    return [pcm[c + 8000 * ch::ch] for c in range(4)]


def rms_db(x):
    acc = sum(v * v for v in x)
    return None if acc == 0 else 10 * math.log10(acc / max(1, len(x)) / 32768.0 ** 2)


def tone_db(x, f, fs=16000):
    """level of the sine at f in the samples, dBFS: correlated over a whole
    number of cycles (no window leakage)"""
    spc = fs // math.gcd(fs, f)          # samples per cycle: 16 for 1 kHz at 16 kHz
    n = len(x) // spc * spc
    re = sum(v * math.cos(2 * math.pi * f * i / fs) for i, v in enumerate(x[:n])) * 2 / n
    im = sum(v * math.sin(2 * math.pi * f * i / fs) for i, v in enumerate(x[:n])) * 2 / n
    return 20 * math.log10(max(1e-9, math.hypot(re, im)) / 32768.0)


def check(name, ok, detail=""):
    RESULTS.append((name, bool(ok)))
    print("%s %-62s %s" % ("PASS" if ok else "FAIL", name, str(detail)[:150]), flush=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="192.168.9.1")
    ap.add_argument("--port", type=int, default=80)
    ap.add_argument("--user", default="root")
    ap.add_argument("--password", default=os.environ.get("RG_PW", ""))
    a = ap.parse_args()
    if not a.password:
        print("RG_PW (glasses root password) not set")
        return 2
    tok = ""

    def req(method, path, body=None, headers=None, raw=None):
        c = http.client.HTTPConnection(a.host, a.port, timeout=40)
        h = dict(headers or {})
        if tok:
            h["Authorization"] = "Bearer " + tok
        if body is not None:
            raw = json.dumps(body).encode()
            h["Content-Type"] = "application/json"
        c.request(method, path, body=raw, headers=h)
        r = c.getresponse()
        data = r.read()
        c.close()
        return r.status, data

    def gcall(obj, method, args=None):
        st, data = req("POST", "/v1/call", {"object": "regoggles." + obj, "method": method,
                                            "args": args or {}})
        j = json.loads(data)
        return st, (j.get("result") if st == 200 else j)

    def call(method, args=None):
        return gcall("audio", method, args)

    def wait_idle(rid, seconds=20):
        t0 = time.time()
        while time.time() - t0 < seconds:
            st, r = gcall("capture", "capture.status")
            if st == 200 and r.get("id") == rid and r.get("active") is False:
                return r
            time.sleep(0.5)
        return {}

    def record(extra, secs=2.5, types=("audio",)):
        """a capture session; (status, reply, final status, audio.wav bytes)"""
        st, r = gcall("capture", "capture.start", dict({"types": list(types)}, **extra))
        if st != 200:
            return st, r, None, b""
        rid = r.get("id", "")
        time.sleep(secs)
        gcall("capture", "capture.stop", {})
        fin = wait_idle(rid)
        _, wav = req("GET", "/v1/files/download?id=%s&name=audio.wav" % rid)
        return st, r, fin, wav

    st, data = req("POST", "/v1/call", {"object": "regoggles.auth", "method": "auth.login",
                                        "args": {"user": a.user, "password": a.password}})
    tok = (json.loads(data).get("result") or {}).get("token", "")
    check("login", bool(tok), st)

    # ── the catalogue and the capabilities ──────────────────────────────
    st, s = call("audio.status")
    mics = s.get("mics") if st == 200 else None
    check("audio.status lists the three microphones", isinstance(mics, list)
          and [m.get("id") for m in mics] == [0, 1, 2]
          and [m.get("name") for m in mics] == ["left", "right", "middle"], mics)
    check("status: capability bits and the last selection",
          s.get("mic_select") is True and s.get("mic_three") is True and s.get("gain_ok") is True
          and isinstance(s.get("mic_selected"), list) and isinstance(s.get("rec_gain_db"), int),
          (s.get("mic_select"), s.get("mic_three"), s.get("gain_ok"), s.get("mic_selected"),
           s.get("rec_gain_db")))
    vol = s.get("volume") or {}
    check("status: volume with its range", isinstance(vol.get("music_db"), int)
          and isinstance(vol.get("voice_db"), int) and isinstance(vol.get("tone_db"), int)
          and vol.get("min_db") == -96 and vol.get("max_db") == -12, vol)
    check("api.manifest knows the new arguments",
          all(k in (gcall("api", "api.manifest")[1].get("api", {}).get("objects", {})
               .get("regoggles.audio", {}).get("audio.record.start", {}))
              for k in ("mics", "gain_db"))
          and "audio.volume.set" in gcall("api", "api.manifest")[1].get("api", {}).get("objects", {})
          .get("regoggles.audio", {}))

    # ── volume ──────────────────────────────────────────────────────────
    st, v = call("audio.volume.get")
    check("volume.get = status.volume", st == 200 and all(v.get(k) == vol.get(k)
          for k in ("music_db", "voice_db", "tone_db", "min_db", "max_db")), v)
    st, r = call("audio.volume.set", {"music_db": 5})
    check("volume.set above the cap → 400", st == 400 and r.get("error") == "E_INVAL", (st, r))
    st, r = call("audio.volume.set", {"tone_db": -200})
    check("volume.set below the floor → 400", st == 400, (st, r))
    st, r = call("audio.volume.set", {"music_db": -20, "voice_db": -18, "tone_db": -16})
    check("volume.set the three streams → echoed", st == 200 and [r.get(k) for k in
          ("music_db", "voice_db", "tone_db")] == [-20, -18, -16], (st, r))
    st, v2 = call("audio.volume.get")
    check("volume.get reads them back", st == 200 and [v2.get(k) for k in
          ("music_db", "voice_db", "tone_db")] == [-20, -18, -16], v2)
    st, s = call("audio.status")
    check("status.volume follows", (s.get("volume") or {}).get("voice_db") == -18, s.get("volume"))
    st, r = call("audio.volume.set", {})
    check("volume.set with nothing to set → 400", st == 400, (st, r))

    # ── selections: signal in the chosen slots only ─────────────────────
    for sel in ([1], [2], [0, 2], [1, 2]):
        st, r, fin, wav = record({"audio_mics": sel})
        db = [rms_db(x) for x in slots(wav)] if wav[:4] == b"RIFF" else [None] * 4
        want = all(db[c] is not None for c in sel) and all(db[c] is None for c in range(4) if c not in sel)
        check("mics %s: those slots carry signal, the rest are zero" % sel, st == 200 and want,
              ["%.1f" % d if d is not None else "zero" for d in db])
        check("mics %s: the session notes them" % sel, (fin or {}).get("audio_mics") == sel
              and (fin or {}).get("audio_gain_db") == 0,
              ((fin or {}).get("audio_mics"), (fin or {}).get("audio_gain_db")))
    st, r, fin, wav = record({})
    db = [rms_db(x) for x in slots(wav)] if wav[:4] == b"RIFF" else [None] * 4
    check("no selection given: all three, noted as [0, 1, 2]", st == 200
          and all(db[c] is not None for c in (0, 1, 2)) and db[3] is None
          and (fin or {}).get("audio_mics") == [0, 1, 2],
          ["%.1f" % d if d is not None else "zero" for d in db])
    st, r, fin, wav = record({"audio_mics": [0, 2], "audio_gain_db": 5})
    check("mics + gain are noted by the session", (fin or {}).get("audio_mics") == [0, 2]
          and (fin or {}).get("audio_gain_db") == 5, (fin or {}).get("audio_mics"))
    st, s = call("audio.status")
    check("status: mic_selected / rec_gain_db of the last recording",
          s.get("mic_selected") == [0, 2] and s.get("rec_gain_db") == 5,
          (s.get("mic_selected"), s.get("rec_gain_db")))

    # ── the gain moves the level by the asked dB (a tone from the speaker) ──
    fmt = lambda d: "n/a" if d is None else "%.1f dBFS" % d
    name = "rg-audio-sel-%d.wav" % int(time.time())
    req("POST", "/v1/audio/upload?name=" + name, raw=make_tone(16000, 1000, 8.0, amp=6000),
        headers={"Content-Type": "application/octet-stream"})
    call("audio.volume.set", {"music_db": -30})       # headroom: +20 dB must not hit the limiter
    ref = {}
    for gain in (0, 20, -20):
        call("audio.play", {"name": name})
        time.sleep(0.6)
        st, r_, fin, wav = record({"audio_mics": [1], "audio_gain_db": gain}, secs=2.5)
        call("audio.play.stop")
        ref[gain] = tone_db(slots(wav)[1], 1000) if wav[:4] == b"RIFF" else None
        check("gain %+d: session recorded, the tone is there" % gain, st == 200
              and (fin or {}).get("audio_gain_db") == gain
              and ref[gain] is not None and ref[gain] > -90, "tone %s" % fmt(ref[gain]))
    up = ref[20] - ref[0] if None not in (ref[20], ref[0]) else None
    down = ref[-20] - ref[0] if None not in (ref[-20], ref[0]) else None
    check("+20 dB lifts the tone by 20 ± 2 dB", up is not None and 18 <= up <= 22,
          "%s → %s (%+.1f)" % (fmt(ref[0]), fmt(ref[20]), up or 0))
    check("-20 dB lowers it by 20 ± 2 dB", down is not None and -22 <= down <= -18,
          "%s → %s (%+.1f)" % (fmt(ref[0]), fmt(ref[-20]), down or 0))
    call("audio.delete", {"name": name})

    # ── the primitive's own arguments and the refusals ──────────────────
    st, r = gcall("capture", "capture.start", {"types": ["audio"]})
    rid = r.get("id", "") if st == 200 else ""
    time.sleep(0.6)
    gcall("capture", "capture.stop", {})
    wait_idle(rid)
    st, r = call("audio.record.start", {"dir": "/mnt/UDISK/recordings/" + rid, "mics": [1], "gain_db": 5})
    check("audio.record.start {mics, gain_db} → accepted with them", st == 200
          and r.get("mics") == [1] and r.get("gain_db") == 5, (st, r))
    st, r = call("audio.record.start", {"dir": "/mnt/UDISK/recordings/" + rid})
    check("a second start → 409", st == 409, st)
    call("audio.record.stop")
    time.sleep(1.0)
    for bad, why in (({"mics": [3]}, "id 3"), ({"mics": [1, 1]}, "a repeated id"),
                     ({"mics": ["left"]}, "a name"), ({"mics": [0], "enc": True}, "mics with ENC"),
                     ({"gain_db": 31}, "gain 31"), ({"gain_db": -31}, "gain -31")):
        st, r = call("audio.record.start", dict({"dir": "/mnt/UDISK/recordings/" + rid}, **bad))
        check("audio.record.start refuses %s → 400" % why, st == 400 and r.get("error") == "E_INVAL", (st, r))
    gcall("files", "files.delete", {"id": rid})
    for bad, why in (({"audio_mics": [3]}, "mic id 3"), ({"audio_mics": [2, 2]}, "a repeated mic"),
                     ({"audio_mics": [1], "enc": True}, "mics with ENC"),
                     ({"audio_gain_db": 40}, "gain 40"), ({"audio_mics": "12"}, "mics not a list")):
        st, r = gcall("capture", "capture.start", dict({"types": ["audio"]}, **bad))
        check("capture.start refuses %s → 400" % why, st == 400 and r.get("error") == "E_INVAL", (st, r))
    st, r = gcall("capture", "capture.start", {"types": ["imu0"], "audio_mics": [1]})
    check("capture.start: audio_mics without the audio type → 400", st == 400, (st, r))
    st, r = gcall("camera", "camera.record.start", {"cam": 0, "dir": "/mnt/UDISK/recordings/" + rid,
                                                    "mics": [1]})
    check("camera.record.start: mics without an audio track → 400", st == 400, (st, r))

    # ── with video: the AAC track, twice in one media process ───────────
    st, r = gcall("camera", "camera.stream.start", {"cam": 0})
    check("camera.stream.start (the process stays across sessions)", st == 200, (st, r))
    time.sleep(2.5)
    st, r = gcall("capture", "capture.start", {"types": ["video0", "audio"], "audio_mics": [2],
                                               "audio_gain_db": 3, "segment_s": 0})
    rid = r.get("id", "") if st == 200 else ""
    check("capture.start video + audio with a selection → accepted", st == 200 and bool(rid), (st, r))
    time.sleep(3.0)
    st, c = gcall("capture", "capture.status")
    au = (c.get("tracks") or {}).get("audio") if st == 200 else None
    check("the session has its AAC track (no error)", c.get("id") == rid and isinstance(au, dict)
          and au.get("mode") == "mp4" and not au.get("error") and c.get("audio_mics") == [2]
          and c.get("audio_gain_db") == 3, (c.get("audio_mics"), au))
    gcall("capture", "capture.stop", {})
    fin = wait_idle(rid)
    check("the closed session notes mics [2] and gain 3", fin.get("audio_mics") == [2]
          and fin.get("audio_gain_db") == 3, (fin.get("audio_mics"), fin.get("audio_gain_db")))
    st, r = gcall("capture", "capture.start", {"types": ["video0", "audio"], "audio_mics": [1],
                                               "segment_s": 0})
    rid2 = r.get("id", "") if st == 200 else ""
    time.sleep(3.0)
    gcall("capture", "capture.stop", {})
    fin2 = wait_idle(rid2)
    st, lg = gcall("log", "log.tail", {"name": "media-pipeline", "lines": 60})
    lines = lg.get("lines") if st == 200 else []
    text = "\n".join(lines) if isinstance(lines, list) else str(lines)
    check("second session in the same process: its audio track came back",
          bool(rid2) and isinstance((fin2.get("tracks") or {}).get("audio"), dict)
          and not (fin2.get("tracks") or {}).get("audio", {}).get("error")
          and "capture unavailable" not in text and text.count("capture open:") >= 2,
          (text.count("capture open:"), "capture unavailable" in text))
    gcall("camera", "camera.stream.stop", {"cam": 0})
    for r_ in (rid, rid2):
        gcall("files", "files.delete", {"id": r_})

    # ── the volume stands after it all ──────────────────────────────────
    st, v3 = call("audio.volume.get")
    check("volume unchanged after the sessions", st == 200 and v3.get("tone_db") == -16, v3.get("tone_db"))
    st, r = call("audio.volume.set", {"music_db": -12, "voice_db": -12, "tone_db": -12})
    check("volume restored to the defaults", st == 200, (st, r))

    failed = [n for n, ok in RESULTS if not ok]
    print("\n=== %d checks, %d passed, %d failed ===" % (len(RESULTS), len(RESULTS) - len(failed), len(failed)))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
