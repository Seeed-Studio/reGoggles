#!/usr/bin/env python3
"""mp4-pair-check.py — which microphones the MP4's stereo track carries.

    RG_PW=<root password> python3 mp4-pair-check.py --host 192.168.9.1

Slot 0 is the left microphone, 1 the right one, 2 the middle one: the track
takes left and right when both are picked, else the lowest and the highest
picked slot, and one microphone goes to both channels. Each selection below
is a short video + audio session; the media process logs its pair at the
capture open ("L = slot a, R = slot b") and that line is what is checked.
Exit code 0 iff every selection came out as expected.
"""
import argparse
import http.client
import json
import os
import re
import sys
import time

RESULTS = []


def check(name, ok, detail=""):
    RESULTS.append(bool(ok))
    print("%s %-56s %s" % ("PASS" if ok else "FAIL", name, str(detail)[:120]), flush=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="192.168.9.1")
    ap.add_argument("--port", type=int, default=80)
    ap.add_argument("--user", default="root")
    ap.add_argument("--password", default=os.environ.get("RG_PW", ""))
    a = ap.parse_args()
    if not a.password:
        print("RG_PW (glasses root password) not set", file=sys.stderr)
        return 2
    tok = ""

    def req(method, path, body=None):
        c = http.client.HTTPConnection(a.host, a.port, timeout=40)
        h = {}
        if tok:
            h["Authorization"] = "Bearer " + tok
        raw = None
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

    st, data = req("POST", "/v1/call", {"object": "regoggles.auth", "method": "auth.login",
                                        "args": {"user": a.user, "password": a.password}})
    tok = (json.loads(data).get("result") or {}).get("token", "")
    check("login", bool(tok), st)
    st, r = gcall("camera", "camera.stream.start", {"cam": 0})
    check("camera.stream.start", st == 200, (st, r))
    time.sleep(2.5)
    cases = [([0, 1, 2], (0, 1)), ([0, 1], (0, 1)), ([1, 2], (1, 2)), ([0, 2], (0, 2)),
             ([0], (0, 0)), ([1], (1, 1)), ([2], (2, 2))]
    ok_all = st == 200
    for mics, want in cases:
        st, r = gcall("capture", "capture.start", {"types": ["video0", "audio"], "audio_mics": mics,
                                                   "segment_s": 0})
        rid = r.get("id", "") if st == 200 else ""
        if st != 200:
            check("mics %s: session starts" % mics, False, (st, r))
            ok_all = False
            continue
        time.sleep(4.0)
        gcall("capture", "capture.stop", {})
        for _ in range(40):
            st, c = gcall("capture", "capture.status")
            if st == 200 and c.get("id") == rid and c.get("active") is False:
                break
            time.sleep(0.5)
        st, lg = gcall("log", "log.tail", {"name": "media-pipeline", "lines": 80})
        lines = lg.get("lines") if st == 200 else []
        text = "\n".join(lines) if isinstance(lines, list) else str(lines)
        found = re.findall(r"mics 0x[0-9a-f]+ gain -?\d+ dB: L = slot (\d+), R = slot (\d+)", text)
        got = tuple(int(x) for x in found[-1]) if found else None
        check("mics %s: the MP4 track takes %s" % (mics, want), got == want, "got %s" % (got,))
        ok_all = ok_all and got == want
        gcall("files", "files.delete", {"id": rid})
    gcall("camera", "camera.stream.stop", {"cam": 0})
    print("\n=== %d checks, %d passed, %d failed ===" % (len(RESULTS), sum(RESULTS),
                                                       len(RESULTS) - sum(RESULTS)))
    return 0 if ok_all and all(RESULTS) else 1


if __name__ == "__main__":
    sys.exit(main())
