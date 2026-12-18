#!/usr/bin/env python3
"""stall-check.py — back-to-back dual recordings: nothing may stall as the
recordings pile up (the sealed segments' page cache
used to push the libraries out of a 70 MB kernel, and every stream start
and thumbnail grab then stalled, worse with every round).

Runs where it reaches the gateway (RG_PW in the environment is the root
password):

    RG_PW=... python3 stall-check.py [--host 192.168.9.1] [--rounds 6]
        [--duration 36] [--segment 10] [--snap-ms 3000] [--keep]

Each round is a dual 2000x1488 recording with audio that ends by its
duration timer; the round's window of the media-pipeline log is read
back through log.tail. Checked per round: the session ended on time (a
first attempt that never produced a frame shows as still recording),
both cameras delivered enough frames in their first 10 s window, every
later 10 s window is at least 95% (the steady state must not degrade
as the rounds pile up), few frames lost at the writer queues (up to 20:
the stream start still loses a few, the remainder), every thumbnail
grab under the limit. Printed per round: the first 10 s window's frame
count of both cameras (321 is complete) and the lowest later window.
Stdlib only. Exit code 0 iff every check passed. --keep leaves the
sessions on the device.
"""

import argparse
import json
import os
import re
import sys
import time
import urllib.error
import urllib.request

RESULTS = []


def check(name, ok, detail=""):
    RESULTS.append(bool(ok))
    print("%s %-34s %s" % ("PASS" if ok else "FAIL", name, str(detail)[:110]))


class Gateway:
    def __init__(self, host, user, password):
        self.base = "http://%s" % host
        st, r = self.call("auth", "auth.login", {"user": user, "password": password})
        self.tok = r.get("token", "") if st == 200 else ""
        if not self.tok:
            sys.exit("login failed: %s %s" % (st, r))

    def call(self, obj, method, args=None, t=40):
        req = urllib.request.Request(self.base + "/v1/call",
                                     data=json.dumps({"object": "regoggles." + obj, "method": method,
                                                      "args": args or {}}).encode())
        req.add_header("Content-Type", "application/json")
        tok = getattr(self, "tok", "")
        if tok:
            req.add_header("Authorization", "Bearer " + tok)
        try:
            with urllib.request.urlopen(req, timeout=t) as r:
                body = json.loads(r.read())
                return r.status, body.get("result", body)
        except urllib.error.HTTPError as e:
            return e.code, json.loads(e.read() or b"{}")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--user", default="root")
    ap.add_argument("--password", default=os.environ.get("RG_PW", ""))
    ap.add_argument("--rounds", type=int, default=6)
    ap.add_argument("--duration", type=int, default=36)
    ap.add_argument("--segment", type=int, default=10)
    ap.add_argument("--snap-ms", type=int, default=3000)
    ap.add_argument("--start-frames", type=int, default=190,
                    help="frames each camera must deliver in its first 10 s window")
    ap.add_argument("--full-frames", type=int, default=285,
                    help="frames every later 10 s window must deliver (95 %% of 30 fps)")
    ap.add_argument("--max-drops", type=int, default=20,
                    help="frames each writer queue may drop per round")
    ap.add_argument("--keep", action="store_true")
    a = ap.parse_args()
    g = Gateway(a.host, a.user, a.password)

    for rnd in range(1, a.rounds + 1):
        st, r = g.call("capture", "capture.start", {"types": ["video0", "video1", "audio"],
                                                    "segment_s": a.segment, "duration_s": a.duration})
        if st != 200:
            check("round %d: capture.start" % rnd, False, "%s %s" % (st, r))
            break
        d = r.get("dir", "")
        time.sleep(a.duration + 26)
        _, s = g.call("capture", "capture.status", {})
        state = (s or {}).get("state")
        if state == "recording":
            g.call("capture", "capture.stop", {})
            time.sleep(8)
        _, t = g.call("log", "log.tail", {"name": "media-pipeline", "lines": 1000}, t=60)
        lines = (t or {}).get("lines", [])
        try:
            i = next(k for k, l in enumerate(lines) if "dir=" + d in l)
        except StopIteration:
            i = None
        win = []
        if i is not None:
            end = next((k for k in range(i + 1, len(lines)) if "=== reGlasses" in lines[k]), len(lines))
            win = lines[i:end]
        rates = {0: [], 1: []}
        for l in win:
            m = re.search(r"venc cam(\d): (\d+) frames/10s", l)
            if m:
                rates[int(m.group(1))].append(int(m.group(2)))
        vdrop = sum(int(x) for x in re.findall(r"recorder cam\d: (\d+) frames dropped", "\n".join(win)))
        adrop = sum(1 for l in win if "audio frame dropped" in l)
        snaps = [int(x) for x in re.findall(r"\(\d+ B, (\d+) ms: vi", "\n".join(win))]
        slowest = max(snaps) if snaps else 0
        first = [rates[c][0] if rates[c] else 0 for c in (0, 1)]
        print("round %d: first 10 s %d/%d frames, lowest later window %s/%s, video dropped %d, "
              "audio dropped %d, grabs %d (slowest %.2f s), state %s" % (
                  rnd, first[0], first[1],
                  min(rates[0][1:]) if len(rates[0]) > 1 else "-",
                  min(rates[1][1:]) if len(rates[1]) > 1 else "-",
                  vdrop, adrop, len(snaps), slowest / 1000.0, state))
        check("round %d: ended on time" % rnd, state == "closed", state)
        check("round %d: window in the log" % rnd, bool(win), d)
        check("round %d: both cameras started" % rnd, min(first) >= a.start_frames, "%d/%d" % tuple(first))
        later = [min(r[1:]) if len(r) > 1 else 0 for r in (rates[0], rates[1])]
        check("round %d: full rate kept" % rnd,
              all(len(rates[c]) > 1 for c in (0, 1)) and min(later) >= a.full_frames,
              "%d/%d" % tuple(later))
        check("round %d: few video frames dropped" % rnd, vdrop <= a.max_drops, vdrop)
        check("round %d: few audio frames dropped" % rnd, adrop <= a.max_drops, adrop)
        check("round %d: grabs under %d ms" % (rnd, a.snap_ms), snaps and slowest < a.snap_ms, slowest)
        if not a.keep:
            g.call("files", "files.delete", {"id": os.path.basename(d.rstrip("/"))})
        time.sleep(3)

    bad = RESULTS.count(False)
    print("RESULT pass=%d fail=%d" % (RESULTS.count(True), bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
