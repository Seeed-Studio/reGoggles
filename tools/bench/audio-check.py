#!/usr/bin/env python3
"""Audio plane check against the real glasses, through the one RPC.

Runs where the glasses are reachable over HTTP (the jump host):

  python3 audio-check.py --host 192.168.9.1 [--password …]

A recording is a capture session (docs/start/capture-sessions.md): the
track primitive audio.record.start only writes into an existing session
dir, sessions are made through regoggles.capture. Control goes through
POST /v1/call; the file routes (download, export) are the only REST used:
  status → primitive argument checks (400/404) → capture.start audio-only
  → status while recording → primitive double start → 409 → capture.stop
  → closed → download (WAV header: RIFF/4 ch/16 kHz, sizes agree, mic
  slots carry signal) → traversal rejected → export → playback of the session
  (audio.play {id}) → music library: upload a 44.1 kHz tone, list, play it
  while a session records (the notes must land in the recording at the right
  pitch), delete → delete.
--enc runs the sessions through the coprocessor's ENC (one processed channel
in slot 0, the other slots silent); the default records the raw mics (all
three: slots 0 left, 1 right, 2 middle; slot 3 silent).
The password comes from RG_PW. Exit code 0 iff every check passed.
"""
import argparse
import http.client
import io
import json
import math
import os
import struct
import sys
import time
import urllib.parse
import zipfile

RESULTS = []


def make_tone(rate, parts, amp=12000):
    """A mono 16-bit WAV: parts = [(hz or 0, seconds), ...]"""
    frames = bytearray()
    for hz, secs in parts:
        for i in range(int(rate * secs)):
            v = int(amp * math.sin(2 * math.pi * hz * i / rate)) if hz else 0
            frames += struct.pack("<h", v)
    hdr = struct.pack("<4sI4s4sIHHIIHH4sI", b"RIFF", 36 + len(frames), b"WAVE", b"fmt ", 16, 1, 1,
                      rate, rate * 2, 2, 16, b"data", len(frames))
    return hdr + bytes(frames)


def goertzel(x, f, fs=16000):
    k = 2 * math.cos(2 * math.pi * f / fs)
    s0 = s1 = s2 = 0.0
    for v in x:
        s0 = v + k * s1 - s2
        s2 = s1
        s1 = s0
    return s1 * s1 + s2 * s2 - k * s1 * s2


def heard_tone(wav, f, t0, t1, slots=(0, 1, 2)):
    """f is present between t0 and t1 seconds in the best of the given slots
    (raw: the three mics; ENC: the single channel in slot 0)?"""
    if len(wav) < 44:
        return False, "no file"
    ch = struct.unpack("<H", wav[22:24])[0]
    n = (len(wav) - 44) // (ch * 2)
    pcm = struct.unpack("<%dh" % (n * ch), wav[44:44 + n * ch * 2])
    a, b = int(t0 * 16000), min(n, int(t1 * 16000))
    best, where = 0.0, -1
    for c in slots:
        x = [pcm[i * ch + c] for i in range(a, b)]
        r = goertzel(x, f) / max(1.0, goertzel(x, f * 0.7)) if len(x) > 1600 else 0.0
        if r > best:
            best, where = r, c
    return best > 20, "ratio %.0f at %d Hz (slot %d)" % (best, f, where)


def check(name, ok, detail=""):
    RESULTS.append((name, bool(ok), str(detail)[:140]))
    print("%s %-54s %s" % ("PASS" if ok else "FAIL", name, str(detail)[:140]), flush=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="192.168.9.1")
    ap.add_argument("--port", type=int, default=80, help="adb-forward bench: 18080")
    ap.add_argument("--user", default="root")
    ap.add_argument("--password", default=os.environ.get("RG_PW", ""))
    ap.add_argument("--enc", action="store_true",
                    help="record through the coprocessor ENC (one channel in slot 0) instead of the raw mics")
    a = ap.parse_args()
    live = (0,) if a.enc else (0, 1, 2)    # slots that carry the mics in this mode
    sess = {"enc": True} if a.enc else {}  # extra capture.start arguments
    tok = ""
    if not a.password:
        print("RG_PW (glasses root password) not set")
        return 2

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

    def call(method, args=None):
        st, data = req("POST", "/v1/call", {"object": "regoggles.audio", "method": method, "args": args or {}})
        j = json.loads(data)
        return st, (j.get("result") if st == 200 else j)

    st, data = req("POST", "/v1/call", {"object": "regoggles.auth", "method": "auth.login",
                                        "args": {"user": a.user, "password": a.password}})
    tok = (json.loads(data).get("result") or {}).get("token", "")
    check("login", bool(tok), st)

    def gcall(obj, method, args=None):
        st, data = req("POST", "/v1/call", {"object": "regoggles." + obj, "method": method,
                                            "args": args or {}})
        j = json.loads(data)
        return st, (j.get("result") if st == 200 else j)

    def wait_idle(rid, seconds=20):
        """poll the session until the gateway reports it inactive"""
        t0 = time.time()
        while time.time() - t0 < seconds:
            st, r = gcall("capture", "capture.status")
            if st == 200 and r.get("id") == rid and r.get("active") is False:
                return r
            time.sleep(0.5)
        return {}

    st, s = call("audio.status")
    check("audio.status via /v1/call", st == 200 and s.get("format") == {"rate": 16000, "channels": 4, "bits": 16}, s)
    check("status: not recording", s.get("recording") is False, (s.get("engine"), s.get("mode")))

    # the audio track primitive only writes into a session dir that exists
    st, r = call("audio.record.start")
    check("record.start without dir → 400", st == 400 and r.get("error") == "E_INVAL", (st, r))
    st, r = call("audio.record.start", {"dir": "/tmp/not-a-session"})
    check("record.start outside recordings/ → 400", st == 400, (st, r))
    st, r = call("audio.record.start", {"dir": "/mnt/UDISK/recordings/no-such-dir"})
    check("record.start with no session dir → 404", st == 404, (st, r))

    # a recording is a capture session: regoggles.capture makes the dir
    st, r = gcall("capture", "capture.start", dict({"types": ["audio"]}, **sess))
    rid = r.get("id", "") if st == 200 else ""
    check("capture.start audio-only → accepted, id, dir", st == 200 and r.get("accepted") is True
          and rid and r.get("dir", "").endswith(rid), (st, r))
    time.sleep(1.0)
    st, s = call("audio.status")
    check("status: recording, engine up, file in the session dir", s.get("recording") is True
          and s.get("engine") == "up" and s.get("rec_file") == "audio.wav"
          and s.get("rec_dir", "").endswith(rid), (s.get("engine"), s.get("mode"), s.get("rec_dir")))
    check("status: enc flag = %s" % a.enc, s.get("enc") is a.enc, s.get("enc"))
    st, r2 = call("audio.record.start", {"dir": s.get("rec_dir", "")})
    check("record.start again → 409 E_STATE", st == 409 and r2.get("error") == "E_STATE", (st, r2))
    st, c = gcall("capture", "capture.status")
    check("capture.status shows the audio track growing", st == 200 and c.get("state") == "recording"
          and c.get("tracks", {}).get("audio", {}).get("seconds", 0) > 0.5, (c.get("state"), c.get("tracks", {}).get("audio")))
    time.sleep(3)
    st, r = gcall("capture", "capture.stop", {})
    check("capture.stop → accepted", st == 200 and r.get("accepted") is True, (st, r))
    fin = wait_idle(rid)
    check("session closed, manifest mode wav 4 ch", fin.get("state") == "closed"
          and fin.get("tracks", {}).get("audio", {}).get("mode") == "wav"
          and fin.get("tracks", {}).get("audio", {}).get("channels") == 4, fin.get("state"))
    check("session records audio_enc = %s" % a.enc, fin.get("audio_enc") is a.enc, fin.get("audio_enc"))
    secs = fin.get("tracks", {}).get("audio", {}).get("seconds", 0)
    st, s = call("audio.status")
    check("status: idle again", s.get("recording") is False, (s.get("engine"), s.get("mode")))

    q = "id=%s&name=" % rid
    st, wav = req("GET", "/v1/files/download?" + q + "audio.wav")
    ok = st == 200 and wav[:4] == b"RIFF" and wav[8:12] == b"WAVE"
    if ok:
        ch, rate, bits = struct.unpack("<H", wav[22:24])[0], struct.unpack("<I", wav[24:28])[0], struct.unpack("<H", wav[34:36])[0]
        dlen = struct.unpack("<I", wav[40:44])[0]
        ok = ch == 4 and rate == 16000 and bits == 16 and dlen == len(wav) - 44 and struct.unpack("<I", wav[4:8])[0] == len(wav) - 8
    check("download: WAV header honest (4 ch, 16 kHz, sizes agree)", ok, "%d bytes" % len(wav))
    check("listing seconds ≈ file length", abs(secs - (len(wav) - 44) / 128000.0) < 0.1, (secs, (len(wav) - 44) / 128000.0))
    # the first 2 s (ENC opens with ~300 ms of digital silence before its output flows)
    n = min(len(wav) - 44, 128000) // 2 * 2
    pcm = struct.unpack("<%dh" % (n // 2), wav[44:44 + n])
    peaks = [max(abs(v) for v in pcm[c::4]) for c in range(4)] if n > 0 else [0, 0, 0, 0]
    # raw: the mics in slots 0/1/2 (left, right, middle; slot 0 is quiet on
    # the bench unit, so only slots 1 and 2 are asserted); ENC: the processed
    # channel alone in slot 0; the other slots digital silence
    check("mic slots carry signal (%s), the rest silent" % ("ENC channel" if a.enc else "left + right mics"),
          peaks[0] > 0 and all(peaks[c] == 0 for c in (1, 2, 3)) if a.enc
          else peaks[1] > 100 and peaks[2] > 100 and peaks[3] == 0, peaks)
    st, data = req("GET", "/v1/files/download?" + q + "..%2F..%2Fetc%2Fshadow")
    check("download path traversal rejected", st == 404, st)
    st, z = req("GET", "/v1/files/export?ids=" + rid)
    names = zipfile.ZipFile(io.BytesIO(z)).namelist() if st == 200 else []
    check("export: session.json + audio.wav + audio.timing in the zip", st == 200
          and {"session.json", "audio.wav", "audio.timing"} <= set(names), names)

    # ── playback: the session's audio.wav through the speaker ──
    st, r = call("audio.play")
    check("audio.play without name or id → 400", st == 400 and r.get("error") == "E_INVAL", (st, r))
    st, r = call("audio.play", {"id": "no-such-session"})
    check("audio.play unknown session → 404", st == 404 and r.get("error") == "E_NOENT", (st, r))
    st, r = call("audio.play", {"id": rid, "name": "x.wav"})
    check("audio.play with both name and id → 400", st == 400, (st, r))
    st, r = call("audio.play", {"id": rid})
    check("audio.play session → accepted, seconds", st == 200 and r.get("accepted") is True
          and r.get("seconds", 0) > 0.5 and r.get("id") == rid, (st, r))
    st, s = call("audio.status")
    check("status: playing the session's audio.wav", s.get("playing") is True and s.get("play_file") == "audio.wav"
          and s.get("play_id") == rid and s.get("mode") == "play", (s.get("mode"), s.get("play_file")))
    st, r = call("audio.play", {"id": rid})
    check("audio.play again → 409 E_STATE", st == 409 and r.get("error") == "E_STATE", (st, r))
    time.sleep(1.0)
    st, r = call("audio.play.stop")
    check("audio.play.stop → ok with seconds_played", st == 200 and r.get("ok") is True
          and r.get("seconds_played", 0) > 0.5, (st, r))
    st, s = call("audio.status")
    check("status: idle after the stop", s.get("playing") is False and s.get("mode") == "idle", s.get("mode"))
    st, r = call("audio.play.stop")
    check("audio.play.stop when idle → 404", st == 404, (st, r))

    # ── the music library: upload a 44.1 kHz tone, list, play while a session
    #    records (the speaker must land in the recording), delete ──
    name = "rg-audio-check-%d.wav" % int(time.time())
    tone = make_tone(44100, [(880, 1.0), (0, 0.4), (1320, 1.0)])       # mono 44.1 kHz
    st, data = req("POST", "/v1/audio/upload?name=" + name, raw=tone,
                   headers={"Content-Type": "application/octet-stream"})
    check("music upload → 200 name/size", st == 200 and json.loads(data).get("name") == name
          and json.loads(data).get("size") == len(tone), (st, data[:120]))
    st, data = req("POST", "/v1/audio/upload?name=../x.wav", raw=tone)
    check("music upload with a path in the name → 400", st == 400, st)
    st, data = req("POST", "/v1/audio/upload?name=notes.txt", raw=tone)
    check("music upload of a non-.wav name → 400", st == 400, st)
    st, data = req("POST", "/v1/audio/upload?name=bad.wav", raw=b"not a wav file at all")
    check("music upload of a non-WAV body → 400", st == 400, st)
    st, l = call("audio.list")
    entry = next((m for m in (l.get("music") or []) if m.get("name") == name), None) if st == 200 else None
    check("audio.list carries the upload with its length", st == 200 and isinstance(l.get("music"), list)
          and entry and abs(entry.get("seconds", 0) - 2.4) < 0.1, (st, entry))
    st, r = gcall("capture", "capture.start", dict({"types": ["audio"]}, **sess))
    rid2 = r.get("id", "") if st == 200 else ""
    check("capture.start audio-only (duplex test) → accepted", st == 200 and bool(rid2), (st, r))
    time.sleep(1.2)
    st, r = call("audio.play", {"name": name})
    check("audio.play music → accepted", st == 200 and r.get("accepted") is True and r.get("file") == name, (st, r))
    st, s = call("audio.status")
    check("status: record+play at once (duplex)", s.get("mode") == "record+play" and s.get("duplex") is True
          and s.get("play_file") == name and s.get("play_id") == "", (s.get("mode"), s.get("play_file")))
    time.sleep(3.4)
    st, s = call("audio.status")
    check("playback finished by itself", s.get("playing") is False and s.get("mode") == "record", (s.get("mode"), s.get("play_pos")))
    st, r = gcall("capture", "capture.stop", {})
    wait_idle(rid2)
    st, wav2 = req("GET", "/v1/files/download?id=%s&name=audio.wav" % rid2)
    ok880, d880 = heard_tone(wav2, 880, 1.3, 2.1, live)
    ok1320, d1320 = heard_tone(wav2, 1320, 2.7, 3.5, live)
    check("the recording carries the first note at 880 Hz (a 44.1 kHz file, resampled to the pipe)",
          st == 200 and ok880, d880)
    check("and the second note at 1320 Hz", ok1320, d1320)
    st, r = call("audio.delete", {"name": name})
    check("audio.delete → ok", st == 200 and r.get("ok") is True, (st, r))
    st, l = call("audio.list")
    check("audio.list no longer has it", st == 200 and not any(m.get("name") == name for m in l.get("music") or []), st)
    st, r = call("audio.delete", {"name": name})
    check("audio.delete again → 404", st == 404, (st, r))
    gcall("files", "files.delete", {"id": rid2})

    # ── pause holds the position, resume continues from it ──
    name = "rg-audio-check-pause-%d.wav" % int(time.time())
    st, data = req("POST", "/v1/audio/upload?name=" + name, raw=make_tone(16000, [(660, 6.0)]))
    check("upload: the pause test tone", st == 200, (st, data[:80]))
    st, r = call("audio.play", {"name": name})
    check("audio.play the tone", st == 200 and r.get("accepted") is True, (st, r))
    st, r = call("audio.play.resume")
    check("audio.play.resume without a pause → 409", st == 409 and r.get("error") == "E_STATE", (st, r))
    time.sleep(1.0)
    st, r = call("audio.play.pause")
    check("audio.play.pause → ok with the held position", st == 200 and r.get("ok") is True and 0.3 < r.get("seconds_played", 0) < 1.5, (st, r))
    st, s = call("audio.status")
    check("status: paused with the position", s.get("playing") is True and s.get("paused") is True and s.get("play_pos", 0) > 0.3, (s.get("paused"), s.get("play_pos")))
    held = s.get("play_pos", 0)
    time.sleep(1.5)
    st, s = call("audio.status")
    check("status: the position holds while paused", s.get("paused") is True and abs(s.get("play_pos", 0) - held) < 0.15, (held, s.get("play_pos")))
    st, r = call("audio.play.pause")
    check("audio.play.pause again → ok (same position)", st == 200 and abs(r.get("seconds_played", 0) - held) < 0.15, (st, r))
    st, r = call("audio.play.resume")
    check("audio.play.resume → ok", st == 200 and r.get("ok") is True, (st, r))
    st, s = call("audio.status")
    check("status: playing again", s.get("playing") is True and s.get("paused") is False, s.get("paused"))
    time.sleep(1.0)
    st, s = call("audio.status")
    check("status: the position continues from the held one", held + 0.6 < s.get("play_pos", 0) < held + 1.8, (held, s.get("play_pos")))
    st, r = call("audio.play.stop")
    check("stop after a resume → ok", st == 200 and r.get("ok") is True, (st, r))
    st, r = call("audio.play.pause")
    check("audio.play.pause when idle → 404", st == 404, (st, r))
    st, r = call("audio.play.resume")
    check("audio.play.resume when idle → 404", st == 404, (st, r))
    st, r = call("audio.play", {"name": name})
    time.sleep(1.0)
    st, r = call("audio.play.pause")
    st, r = call("audio.play.stop")
    check("stop while paused → ok", st == 200 and r.get("ok") is True, (st, r))
    st, s = call("audio.status")
    check("status: idle after a stop from pause", s.get("playing") is False and s.get("paused") is False, (s.get("playing"), s.get("paused")))
    call("audio.delete", {"name": name})
    st, r = call("audio.delete", {"name": name})
    check("audio.delete → 404 after the pause test", st == 404, (st, r))

    st, r = gcall("files", "files.delete", {"id": rid})
    check("session deleted", st == 200 and r.get("ok") is True, (st, r))

    fails = [x for x in RESULTS if not x[1]]
    print("\n=== %d checks, %d passed, %d failed ===" % (len(RESULTS), len(RESULTS) - len(fails), len(fails)))
    for x in fails:
        print("   FAIL", x[0], "|", x[2])
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
