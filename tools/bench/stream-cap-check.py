#!/usr/bin/env python3
"""stream-cap-check — the stream height caps for clients that are not on the
USB cable: one camera streaming stays under single_max_h (default 0 = no
cap), both cameras under dual_max_h (default 720); a start is still
answered, the stream comes up at the largest sensor mode under the cap.

    RG_PW=<root password> python3 /tmp/stream-cap-check.py [--host <ip>]

On the glasses (or anywhere that reaches it over a link that is not the
USB cable — from the USB host the caps never apply). Leaves the caps and
the streams as it found them. PASS/FAIL lines; exit 1 when any failed."""
import http.client
import json
import os
import sys
import time

HOST = "127.0.0.1"
if "--host" in sys.argv:
    HOST = sys.argv[sys.argv.index("--host") + 1]
PW = os.environ.get("RG_PW", "")
n_pass = n_fail = 0


def check(name, ok, detail=""):
    global n_pass, n_fail
    n_pass, n_fail = n_pass + (1 if ok else 0), n_fail + (0 if ok else 1)
    print(("PASS: " if ok else "FAIL: ") + name + ("" if ok else "  — %s" % str(detail)[:300]))


def call(obj, meth, args=None, tok=None, t=20):
    c = http.client.HTTPConnection(HOST, 80, timeout=t)
    h = {"Content-Type": "application/json"}
    if tok:
        h["Authorization"] = "Bearer " + tok
    c.request("POST", "/v1/call", body=json.dumps({"object": "regoggles." + obj, "method": meth,
                                                    "args": args or {}}).encode(), headers=h)
    r = c.getresponse()
    b = r.read()
    c.close()
    try:
        j = json.loads(b)
    except ValueError:
        j = {}
    return r.status, (j.get("result") if r.status == 200 else j)


def caps(tok):
    st, r = call("system", "sys.stream", {}, tok)
    return (r.get("dual_max_h"), r.get("single_max_h"), bool(r.get("custom"))) if st == 200 else (None, None, False)


def set_caps(tok, d, s):
    a = {}
    if d is not None:
        a["dual_max_h"] = d
    if s is not None:
        a["single_max_h"] = s
    st, r = call("system", "sys.stream.set", a, tok)
    time.sleep(0.3)             # the gateway learns the new values from the event
    return st, r


def cam_state(tok, cam):
    st, r = call("camera", "camera.status", {}, tok)
    for c in (r.get("cams") or []) if isinstance(r, dict) else []:
        if c.get("id") == cam:
            return c
    return {}


def stop(tok, cam):
    call("camera", "camera.stream.stop", {"cam": cam}, tok)


def main():
    if not PW:
        print("RG_PW (root password) required", file=sys.stderr)
        return 2
    st, r = call("auth", "auth.login", {"user": "root", "password": PW})
    tok = r.get("token", "") if st == 200 else ""
    check("login", bool(tok), (st, r))
    if not tok:
        return 1
    d0, s0, _ = caps(tok)
    check("sys.stream answers the two caps", d0 is not None and s0 is not None, (d0, s0))
    st, r = call("camera", "camera.list", {}, tok)
    cams = (r.get("cameras") or []) if isinstance(r, dict) else []
    present = [c.get("id") for c in cams if c.get("present")]
    modes0 = [m for c in cams if c.get("id") == 0 for m in (c.get("modes") or [])]
    print("     cameras present: %s  caps: dual %s single %s" % (present, d0, s0))
    both = 0 in present and 1 in present
    try:
        st, r = call("camera", "camera.stream.start", {"cam": 0}, tok)
        c0 = cam_state(tok, 0).get("main", {})
        full = max((m.get("h") or 0) for m in modes0) if modes0 else 0
        check("one camera with single_max_h %s: answered, %s" % (s0, "under it" if s0 else "not capped"),
              st == 200 and (0 < c0.get("h", 0) <= s0 and r.get("clamped") is True and r.get("max_h") == s0
                             if s0 else (r.get("clamped") is False and (not full or c0.get("h") == full))),
              (st, r, c0))
        check("the reply carries the size in force", st == 200 and r.get("w") == c0.get("w") and r.get("h") == c0.get("h"), (r, c0))
        stop(tok, 0)
        st, r = set_caps(tok, None, 1080)
        check("single_max_h 1080 set", st == 200 and r.get("single_max_h") == 1080, (st, r))
        st, r = call("camera", "camera.stream.start", {"cam": 0, "main": {"w": 2000, "h": 1488}}, tok)
        c0 = cam_state(tok, 0).get("main", {})
        check("a full-size request is still answered and comes up under the single cap",
              st == 200 and 0 < c0.get("h", 0) <= 1080 and r.get("clamped") is True and r.get("max_h") == 1080, (st, r, c0))
        stop(tok, 0)
        if both:
            st, r = call("camera", "camera.stream.start", {"cams": [0, 1]}, tok)
            m0, m1 = cam_state(tok, 0).get("main", {}), cam_state(tok, 1).get("main", {})
            check("both cameras: each under dual_max_h",
                  st == 200 and 0 < m0.get("h", 0) <= d0 and 0 < m1.get("h", 0) <= d0, (st, r, m0, m1))
            stop(tok, 0)
            stop(tok, 1)
            st, r = call("camera", "camera.stream.start", {"cam": 0}, tok)
            st2, r2 = call("camera", "camera.stream.start", {"cam": 1}, tok)
            m0, m1 = cam_state(tok, 0).get("main", {}), cam_state(tok, 1).get("main", {})
            check("the second camera starts a dual session: the first one is capped too",
                  st == 200 and st2 == 200 and 0 < m0.get("h", 0) <= d0 and 0 < m1.get("h", 0) <= d0, (r, r2, m0, m1))
            stop(tok, 0)
            stop(tok, 1)
        st, r = set_caps(tok, 0, 0)
        check("sys.stream.set 0/0 = no cap", st == 200 and r.get("dual_max_h") == 0 and r.get("single_max_h") == 0, (st, r))
        st, r = call("camera", "camera.stream.start", {"cam": 0}, tok)
        c0 = cam_state(tok, 0).get("main", {})
        check("no cap: the stream comes up at the camera's own size",
              st == 200 and r.get("clamped") is False and c0.get("h", 0) > s0, (st, r, c0))
        stop(tok, 0)
        for bad in ({"dual_max_h": 1}, {"single_max_h": 3000}, {}):
            st, r = set_caps(tok, bad.get("dual_max_h"), bad.get("single_max_h"))
            check("sys.stream.set rejects %s" % (bad or "nothing"), st == 400, (st, r))
        if modes0 and not any((m.get("h") or 0) <= 240 for m in modes0):
            st, r = set_caps(tok, None, 240)
            check("a cap below every sensor mode is accepted as a setting", st == 200, (st, r))
            st, r = call("camera", "camera.stream.start", {"cam": 0}, tok)
            check("camera.stream.start under an impossible cap → 400, nothing runs",
                  st == 400 and not cam_state(tok, 0).get("main"), (st, r))
            stop(tok, 0)
        else:
            print("SKIP: cam0 has a mode at or under 240 px; the impossible-cap case cannot be made")
    finally:
        for cam in (0, 1):
            stop(tok, cam)
        if d0 is not None:
            set_caps(tok, d0, s0)
        d1, s1, _ = caps(tok)
        print("     caps restored: dual %s single %s" % (d1, s1))
    print("==== %d checks, %d passed, %d failed ====" % (n_pass + n_fail, n_pass, n_fail))
    return 0 if not n_fail else 1


if __name__ == "__main__":
    sys.exit(main())
