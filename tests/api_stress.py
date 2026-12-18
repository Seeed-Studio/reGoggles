#!/usr/bin/env python3
"""api_stress.py — concurrency and boundary checks for the /v1/call framework.

Runs ON the glasses, like api_traverse.py (stdlib only). That one walks the
surface method by method; this one hits it in parallel and at its edges:

  concurrency  many callers at once across objects; a slow call in flight
               must not delay the fast ones; conflicting pairs race (exactly
               one wins); a burst beyond the connection cap; several event
               subscribers at once
  boundaries   list paging at its edges; string length edges; a wrong type
               for every declared argument (the gateway checks them against
               the signature the device publishes); oversized, deeply
               nested and non-object bodies; odd object/method names
  aftercare    every daemon still has the pid it started with, and sys.info
               answers as fast as before

  python3 api_stress.py          Exit code 0 iff every check passed.

Side effects on the bench: two Wi-Fi scans, one short video session that
is deleted again, one audio record start/stop in a scratch dir. The radio
is never switched. RG_PW must carry the root password.
"""
import base64
import json
import os
import socket
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request

HOST = "127.0.0.1"
USER = "root"
PASSWORD = os.environ.get("RG_PW", "")

RESULTS = []
T0 = time.time()


def check(name, ok, detail=""):
    RESULTS.append((name, bool(ok), str(detail)))
    print("%s %-62s %s" % ("PASS" if ok else "FAIL", name, str(detail)[:110] if detail else ""), flush=True)


def section(title):
    print("\n== %s ==" % title, flush=True)


def rest(method, path, body=None, token=None, timeout=30, raw_body=None):
    """→ (status, parsed JSON or bytes)"""
    data = raw_body if raw_body is not None else (
        json.dumps(body).encode() if body is not None else None)
    req = urllib.request.Request("http://%s%s" % (HOST, path), data=data, method=method)
    if data is not None and raw_body is None:
        req.add_header("Content-Type", "application/json")
    if token:
        req.add_header("Authorization", "Bearer " + token)
    try:
        r = urllib.request.urlopen(req, timeout=timeout)
        code, payload = r.status, r.read()
    except urllib.error.HTTPError as e:
        code, payload = e.code, e.read()
    except (urllib.error.URLError, OSError) as e:
        return 0, {"error": "E_CONN", "message": str(e)}
    try:
        return code, json.loads(payload)
    except (ValueError, TypeError):
        return code, payload


def call(token, obj, method, args=None, timeout=30):
    """→ (status, result or error envelope)"""
    code, body = rest("POST", "/v1/call", {"object": "regoggles." + obj, "method": method,
                                           "args": {} if args is None else args}, token, timeout)
    return code, (body.get("result") if code == 200 and isinstance(body, dict) else body)


def pids():
    out = {}
    for d in ("regoggles-sysd", "regoggles-camerad", "regoggles-audiod", "regoggles-otad",
              "regoggles-sensord", "regoggles-inputd"):
        p = subprocess.run(["pidof", d], capture_output=True, text=True).stdout.split()
        out[d] = p[0] if p else ""
    p = subprocess.run(["pgrep", "-f", "python3 -m regogglesd"], capture_output=True, text=True).stdout.split()
    out["regogglesd"] = p[0] if p else ""
    return out


def parallel(jobs):
    """Run thunks at once (a barrier, so they really overlap) → per job
    (ran, result, seconds)."""
    n = len(jobs)
    bar = threading.Barrier(n)
    out = [None] * n

    def run(i):
        try:
            bar.wait(timeout=30)
        except threading.BrokenBarrierError:
            out[i] = (False, "barrier", 0.0)
            return
        t = time.time()
        try:
            out[i] = (True, jobs[i](), time.time() - t)
        except Exception as e:              # a crash in a caller is a finding, not a hang
            out[i] = (False, repr(e)[:120], time.time() - t)

    ts = [threading.Thread(target=run, args=(i,), daemon=True) for i in range(n)]
    for t in ts:
        t.start()
    for t in ts:
        t.join(timeout=90)
    return out


def pct(xs, p):
    xs = sorted(xs)
    return xs[min(len(xs) - 1, int(len(xs) * p))] if xs else float("nan")


# ── concurrency ─────────────────────────────────────────────────────

def concurrency(token):
    section("concurrency")
    reads = [("system", "sys.info", None), ("camera", "camera.status", None),
             ("audio", "audio.status", None), ("files", "files.list", {"limit": 5}),
             ("ota", "ota.status", None), ("sensor", "sensor.list", None)]

    def one(k):
        obj, meth, args = reads[k % len(reads)]
        return call(token, obj, meth, args)[0]

    # a burst far beyond the connection cap (24): it must drain, not bounce
    t0 = time.time()
    res = parallel([lambda k=k: one(k) for k in range(12 * 5)])
    took = time.time() - t0
    codes = [r[1] for r in res if r[0]]
    lat = [r[2] for r in res if r[0]]
    check("a burst of 60 reads across 6 objects: every one answered 200 (p50 %.0f ms, max %.0f ms)"
          % (pct(lat, .5) * 1000, max(lat) * 1000),
          codes == [200] * 60, "codes %s" % sorted(set(codes), key=str))
    check("the burst drains: 60 calls in %.1f s (%.0f calls/s)" % (took, 60 / took), took < 15)

    # the same pages asked for at once must come back as the same pages
    full = call(token, "files", "files.list", {"limit": 500})[1]
    ids = [e["id"] for e in (full or {}).get("recordings", [])] if isinstance(full, dict) else []
    n = min(8, max(1, len(ids)))

    def page_i(i):
        st, r = call(token, "files", "files.list", {"limit": 1, "offset": i})
        return st, (r or {}).get("recordings", [{}])[0].get("id") if isinstance(r, dict) else None
    res = parallel([lambda i=i: page_i(i) for i in range(n)])
    got = [r[1][1] for r in res if r[0]]
    check("%d concurrent pages of one list: no cross-talk" % n, len(ids) >= 2 and got == ids[:n])

    # a slow call in flight must not delay the fast ones (the mDNS browse
    # is the slow one now: a scan only answers {accepted})
    slow = {}

    def do_slow():
        slow["r"] = call(token, "discovery", "discovery.list", None, timeout=40)
    th = threading.Thread(target=do_slow, daemon=True)
    th.start()
    time.sleep(0.6)                                  # the browse is now in flight
    res = parallel([lambda: call(token, "system", "sys.info")[0] for _ in range(8)])
    lat = [r[2] for r in res if r[0]]
    ok = [r[1] for r in res if r[0]]
    th.join(timeout=45)
    check("a slow call (discovery.list) in flight: 8 fast calls still 200, max %.0f ms" % (max(lat) * 1000 if lat else -1),
          ok == [200] * 8 and max(lat) < 1.0 and slow.get("r", (0,))[0] == 200)

    def scan_idle():
        """Wait until no scan child is running (the race below needs a quiet radio)."""
        deadline = time.time() + 40
        while time.time() < deadline:
            code, r = call(token, "network.wifi", "wifi.scan.results", None, 10)
            if code == 200 and isinstance(r, dict) and not r.get("scanning"):
                return True
            time.sleep(0.5)
        return False

    # conflicting pairs: exactly one wins
    def race(name, fa, fb, want):
        res = parallel([fa, fb])
        codes = sorted(r[1][0] for r in res if r[0])
        check(name, len(codes) == 2 and codes == want,
              "%s %s" % (codes, [str(r[1][1])[:60] for r in res]))

    if scan_idle():
        race("two scans at once: one 200, one 409",
             lambda: call(token, "network.wifi", "wifi.scan", None, 40),
             lambda: call(token, "network.wifi", "wifi.scan", None, 40), [200, 409])
    else:
        check("two scans at once: one 200, one 409 (radio never went idle)", False)
    time.sleep(1)
    adir = "/mnt/UDISK/recordings/stress-audio"
    subprocess.run(["mkdir", "-p", adir])
    race("two audio.record.start at once: one 200, one 409",
         lambda: call(token, "audio", "audio.record.start", {"dir": adir}, 20),
         lambda: call(token, "audio", "audio.record.start", {"dir": adir}, 20), [200, 409])
    call(token, "audio", "audio.record.stop", None, 20)
    time.sleep(1.0)
    subprocess.run(["rm", "-rf", adir])

    cams = [c["id"] for c in (call(token, "camera", "camera.list")[1] or {}).get("cameras", [])
            if isinstance(c, dict) and c.get("present")]
    rid = ""
    if cams:
        args = {"types": ["video%d" % cams[0]], "segment_s": 2, "duration_s": 4}

        def rec():
            st, r = call(token, "capture", "capture.start", args, 30)
            return st, (r or {}).get("id", "") if isinstance(r, dict) else r
        res = parallel([rec, rec])
        codes = sorted(r[1][0] for r in res if r[0])
        check("two capture.start at once: one 200, one 409", codes == [200, 409],
              "%s %s" % (codes, [str(r[1][1])[:50] for r in res]))
        rid = next((r[1][1] for r in res if r[0] and r[1][0] == 200), "")
        closed = ""
        t0 = time.time()
        while time.time() - t0 < 40 and rid:
            ent = next((e for e in (call(token, "files", "files.list", {"limit": 5})[1] or {}).get("recordings", [])
                        if e["id"] == rid), {})
            if ent.get("state") == "closed":
                closed = ent["state"]
                break
            time.sleep(1.5)
        check("the raced session closes by itself", closed == "closed", rid or "no session")
        if closed:
            race("two deletes of one session at once: one 200, one 404",
                 lambda: call(token, "files", "files.delete", {"id": rid}),
                 lambda: call(token, "files", "files.delete", {"id": rid}), [200, 404])
    else:
        check("a camera is present for the record race", False, cams)

    # the HTTP connection cap: a burst waits for a free slot, a sustained
    # overload gets a clean 503, nothing hangs
    def hold(seconds):
        s = socket.create_connection((HOST, 80), timeout=20)
        s.sendall(("GET / HTTP/1.1\r\nHost: %s\r\n" % HOST).encode())   # no end of head: the server waits
        time.sleep(seconds)
        s.close()
        return "held"
    holders = [threading.Thread(target=hold, args=(9.0,), daemon=True) for _ in range(24)]
    for h in holders:
        h.start()
    time.sleep(1.5)                                   # every slot is now taken

    def raw_get():
        s = socket.create_connection((HOST, 80), timeout=25)
        try:
            s.sendall(("GET / HTTP/1.1\r\nHost: %s\r\nAuthorization: Bearer %s\r\n"
                       "Connection: close\r\n\r\n" % (HOST, token)).encode())
            buf = b""
            while b"\r\n\r\n" not in buf:
                c = s.recv(4096)
                if not c:
                    break
                buf += c
        finally:
            s.close()
        return int(buf.split(b" ")[1]) if buf.startswith(b"HTTP/1.1 ") else 0
    t0 = time.time()
    res = parallel([raw_get] * 6)
    lat = [r[2] for r in res if r[0]]
    codes = [r[1] for r in res if r[0]]
    waited = time.time() - t0
    # the overload lasts longer than the slot wait (4 s): the first caller in
    # line is refused, the rest are served the moment the holders let go
    check("all 24 slots held: the overload is refused with 503 (%d x503, %d x200 after the holders left), nothing hangs (max %.1fs)"
          % (codes.count(503), codes.count(200), max(lat)),
          codes.count(503) >= 1 and set(codes) <= {200, 503} and max(lat) <= 12.0, codes)
    for h in holders:
        h.join(timeout=15)
    t0 = time.time()
    code = raw_get()
    check("slots released: the next caller gets 200 (%.2fs)" % (time.time() - t0), code == 200, code)
    res = parallel([raw_get] * 30)                    # a burst with the slots free
    codes = [r[1] for r in res if r[0]]
    check("a burst of 30 with the slots free: every one 200, max %.1fs" % max(r[2] for r in res),
          codes == [200] * 30, sorted(set(codes)))

    # several event subscribers at once
    subs = []
    try:
        for _ in range(8):
            subs.append(WS("/v1/events?filter=sys.stats&token=" + token))

        def recv(ws):
            return json.loads(ws.recv_text(10)).get("event")
        res = parallel([lambda ws=ws: recv(ws) for ws in subs])
        got = [r[1] for r in res if r[0]]
        check("8 event subscribers at once: every one gets sys.stats within 10 s", got == ["sys.stats"] * 8, got)
    except (RuntimeError, OSError) as e:
        check("8 event subscribers at once", False, repr(e)[:80])
    finally:
        for ws in subs:
            ws.close()


# ── boundaries ──────────────────────────────────────────────────────

def boundaries(token):
    section("boundaries: list paging")
    for obj, meth in (("files", "files.list"),):
        base = call(token, obj, meth, {"limit": 500})[1]
        total = base.get("total") if isinstance(base, dict) else None
        check("%s: a full page carries total" % meth, isinstance(total, int), total)
        for args, field, want, name in (
                ({"limit": 0}, "limit", 50, "limit 0 → the default (50)"),
                ({"limit": -5}, "limit", 50, "limit -5 → the default"),
                ({"limit": 1}, "limit", 1, "limit 1"),
                ({"limit": 100000}, "limit", 500, "limit 100000 → the cap (500)"),
                ({"limit": 500, "offset": -5}, "offset", 0, "offset -5 → 0"),
                ({"limit": "10"}, "limit", None, 'limit "10" (text) → 400'),
                ({"limit": True}, "limit", None, "limit true → 400"),
                ({"limit": 2.5}, "limit", None, "limit 2.5 → 400"),
                ({"offset": "x"}, "offset", None, 'offset "x" (text) → 400')):
            code, r = call(token, obj, meth, args)
            if want is None:
                ok = code == 400 and r.get("error") == "E_INVAL"
            else:
                ok = code == 200 and r.get(field) == want
            check("%s: %s" % (meth, name), ok, (code, r.get(field) if isinstance(r, dict) and "limit" in r else r))
        code, r = call(token, obj, meth, {"offset": 10 ** 9})
        check("%s: offset past the end → empty page, more=false" % meth,
              code == 200 and r.get("count") == 0 and r.get("more") is False, (code, r.get("count")))
        code, r = call(token, obj, meth, {"offset": 10 ** 12})
        check("%s: a huge offset does not blow up" % meth, code == 200, code)
    full = call(token, "files", "files.list", {"limit": 500})[1]["recordings"]
    parts, off = [], 0
    while True:
        code, r = call(token, "files", "files.list", {"limit": 7, "offset": off})
        parts += [e["id"] for e in r["recordings"]]
        if not r.get("more"):
            break
        off += 7
    check("files.list: pages of 7 reassemble the full list (%d sessions)" % len(full),
          parts == [e["id"] for e in full], "%d vs %d" % (len(parts), len(full)))

    section("boundaries: strings")
    code, r = call(token, "network.wifi", "wifi.sta.save", {"ssid": ""})
    check("wifi.sta.save: empty ssid → 400", code == 400, (code, r))
    for label, ssid, psk, want in (("ssid of 32 bytes", "rg-" + "a" * 29, "eight888", 200),
                                   ("ssid of 33 bytes", "rg-" + "a" * 30, "eight888", 400),
                                   ("psk of 7 chars", "rg-psk7", "seven77", 400),
                                   ("psk of 8 chars", "rg-psk8", "eight888", 200),
                                   ("psk of 63 chars", "rg-psk63", "n" * 63, 200),
                                   ("psk of 64 non-hex chars", "rg-psk64", "n" * 64, 400),
                                   ("psk of 65 chars", "rg-psk65", "n" * 65, 400),
                                   ("unicode ssid", "眼镜-测试-Ω", "eight888", 200),
                                   ("ssid with a quote", 'rg"q', "eight888", 200),
                                   ("ssid with a newline", "rg\nline", "eight888", 400),
                                   ("psk with a newline", "rg-psk-nl", "pass\nword", 400)):
        code, r = call(token, "network.wifi", "wifi.sta.save", {"ssid": ssid, "psk": psk})
        check("wifi.sta.save: %s → %d" % (label.replace("\n", "\\n"), want), code == want, (code, r if code != 200 else ""))
        if code == 200:
            code, _ = call(token, "network.wifi", "wifi.sta.forget", {"ssid": ssid})
            if code != 200:
                check("wifi.sta.forget cleanup of %r" % label, False, code)
    saved = call(token, "network.wifi", "wifi.sta.list")[1]
    names = [n["ssid"] for n in saved.get("networks", [])]
    check("wifi.sta.list is clean after the save/forget edges",
          all(not s.startswith("rg") and "眼镜" not in s for s in names), names)
    code, r = call(token, "network.wifi", "wifi.sta.save", {"ssid": 12, "psk": "eight888"})
    check("wifi.sta.save: ssid as a number → 400", code == 400 and "ssid" in str(r.get("message")), (code, r))
    code, r = call(token, "network.wifi", "wifi.sta.save", {"ssid": "rg-ok", "psk": None})
    check("wifi.sta.save: psk null = not given → 400 (psk required)", code == 400, (code, r))

    for label, args, want, err in (("short new password", {"user": "root", "old": "x", "new": "abc"}, 400, "E_INVAL"),
                                   ("64-char new password", {"user": "root", "old": "x", "new": "n" * 64}, 400, "E_INVAL"),
                                   ("new password with a colon", {"user": "root", "old": "x", "new": "abc:def"}, 400, "E_INVAL"),
                                   ("wrong old password", {"user": "root", "old": "definitely-not", "new": "valid-pass-9"}, 403, "E_PERM"),
                                   ("user as a number", {"user": 0, "old": "x", "new": "valid-pass-9"}, 400, "E_INVAL"),
                                   ("new password with a newline", {"user": "root", "old": "x", "new": "abc\ndef"}, 400, "E_INVAL")):
        code, r = call(token, "auth", "auth.password.set", args)
        check("auth.password.set: %s → %d %s" % (label, want, err), code == want and r.get("error") == err, (code, r))

    for label, rid, want, err in (("no id", "", 400, "E_INVAL"), ("32-char unknown id", "x" * 32, 404, "E_NOENT"),
                                  ("33-char id", "x" * 33, 404, "E_NOENT"), ("path traversal", "../../etc/shadow", 404, "E_NOENT"),
                                  ("id as a number", 5, 400, "E_INVAL")):
        code, r = call(token, "files", "files.delete", {} if rid == "" else {"id": rid})
        check("files.delete: %s → %d %s" % (label, want, err), code == want and r.get("error") == err, (code, r))

    # (label, args, status, predicate on the reply)
    for label, args, want, pred in (
            ("lines 0 → one line", {"name": "sysd", "lines": 0}, 200, lambda r: r.get("count") == 1),
            ("lines -5 → one line", {"name": "sysd", "lines": -5}, 200, lambda r: r.get("count") == 1),
            ("lines 10^6 → capped at 1000", {"name": "dmesg", "lines": 10 ** 6}, 200, lambda r: 0 < r.get("count", 0) <= 1000),
            ("lines as text → 400", {"name": "sysd", "lines": "ten"}, 400, None),
            ("lines as a list → 400", {"name": "sysd", "lines": [5]}, 400, None),
            ("empty name → 400", {"name": ""}, 400, None),
            ("500-char name → 404", {"name": "x" * 500}, 404, None),
            ("name as a number → 400", {"name": 7}, 400, None),
            ("name null → 400", {"name": None}, 400, None)):
        code, r = call(token, "log", "log.tail", args)
        check("log.tail: %s" % label, code == want and (pred is None or pred(r)),
              (code, r.get("count") if isinstance(r, dict) and "count" in r else r))

    for label, args in (("epoch 0", {"epoch_ms": 0}), ("epoch just under 2001", {"epoch_ms": 999999999999}),
                        ("epoch as text", {"epoch_ms": "abc"}), ("epoch as a float", {"epoch_ms": 1795520000000.5}),
                        ("epoch as a list", {"epoch_ms": [1]}), ("epoch null → the NTP path is not taken by a null", {"epoch_ms": None})):
        if args["epoch_ms"] is None:
            continue                          # null = not given = the NTP path: not a boundary to poke here
        code, r = call(token, "system", "sys.time.set", args)
        check("sys.time.set: %s → 400 (clock untouched)" % label, code == 400, (code, r))

    for label, args in (("id as text", {"id": "zero"}), ("odr as text", {"odr": "fast"}),
                        ("id as bool", {"id": True})):
        code, r = call(token, "sensor", "sensor.live.start", args)
        check("sensor.live.start: %s → 400" % label, code == 400 and r.get("error") == "E_INVAL", (code, r))

    section("boundaries: a wrong type for every declared argument")
    code, m = call(token, "api", "api.manifest")
    sigs = (m.get("api") or {}).get("objects", {})
    wrong = {"string": 5, "int": "x", "bool": 1, "object": [], "array": {}, "double": "x", "any": None}
    # methods whose typed arguments can be probed with no side effect: the
    # call must be refused before it reaches the daemon
    probe = {("system", "sys.config"), ("system", "sys.ssh"), ("system", "sys.led.set"),
             ("network.wifi", "wifi.radio"), ("network.wifi", "wifi.sta.save"),
             ("network.wifi", "wifi.sta.forget"), ("network.wifi", "wifi.ap.start"),
             ("ota", "ota.cancel"), ("ota", "ota.wq.install"), ("ota", "ota.install.local"),
             ("audio", "audio.play"), ("sensor", "sensor.imu.read"), ("sensor", "sensor.calib.status"),
             ("sensor", "sensor.stream.stop"), ("sensor", "sensor.stream.start"), ("input", "input.release.focus"),
             ("discovery", "discovery.forget"), ("auth", "auth.logout"), ("camera", "camera.stream.stop"),
             ("files", "files.delete"), ("log", "log.tail"), ("files", "files.list")}
    n = bad = 0
    for oname, methods in sorted(sigs.items()):
        obj = oname.replace("regoggles.", "")
        for meth, sig in sorted(methods.items()):
            if (obj, meth) not in probe:
                continue
            for arg, kind in sig.items():
                if kind == "any":
                    continue
                n += 1
                code, r = call(token, obj, meth, {arg: wrong[kind]})
                if not (code == 400 and r.get("error") == "E_INVAL" and arg in str(r.get("message"))):
                    bad += 1
                    print("   not refused: %s.%s %s(%s) → %s %s" % (obj, meth, arg, kind, code, str(r)[:60]))
    check("a wrong type for each of %d declared arguments → 400 naming the argument" % n, n >= 20 and not bad,
          "%d refused, %d not" % (n - bad, bad))
    code, r = call(token, "system", "sys.led.set", {"state": "on", "brightness": 300})
    check("sys.led.set: brightness out of range → 400", code == 400, (code, r))
    code, r = call(token, "network.wifi", "wifi.radio", {"on": False, "restore_s": 99999})
    check("wifi.radio: restore_s out of range → 400, radio untouched", code == 400 and call(token, "network.wifi", "wifi.status")[1].get("radio") is True, (code, r))
    code, r = call(token, "network.wifi", "wifi.radio", {"on": 1})
    check("wifi.radio {on: 1} is refused (it used to read as OFF), radio untouched",
          code == 400 and call(token, "network.wifi", "wifi.status")[1].get("radio") is True, (code, r))
    code, r = call(token, "system", "sys.factory.reset", {"confirm": "true", "keep_wifi": "yes"})
    check("sys.factory.reset: confirm as text → 400, nothing started", code == 400 and "accepted" not in r, (code, r))
    code, r = call(token, "system", "sys.factory.reset", {"confirm": 1})
    check("sys.factory.reset: confirm 1 (integer) → 400, nothing started", code == 400 and "accepted" not in r, (code, r))
    code, r = call(token, "system", "sys.factory.reset", {"confirm": True, "reboot": "no"})
    check("sys.factory.reset: reboot as text with confirm → 400, nothing started", code == 400 and "accepted" not in r, (code, r))
    code, r = call(token, "system", "sys.factory.reset")
    check("sys.factory.reset afterwards still answers the plan", code == 200 and "erase" in r, code)

    section("boundaries: unknown arguments and the body itself")
    junk = {"limit": [1, 2], "offset": {"a": 1}, "zz_id": [], "zz_on": {}, "zz_name": 5, "zz_lines": "ten",
            "zz_enabled": [True], "zz_key": None, "zz_val": [], "zz_psk": 3.5}
    safe = [("system", "sys.info"), ("system", "sys.peripherals"), ("system", "sys.temp"),
            ("system", "sys.thermal"), ("system", "sys.led.list"),
            ("system", "sys.config"), ("system", "sys.ssh"), ("network.wifi", "wifi.status"), ("network.wifi", "wifi.radio"),
            ("network.wifi", "wifi.sta.list"), ("ota", "ota.status"), ("ota", "ota.list.local"), ("ota", "ota.wq.status"),
            ("sensor", "sensor.list"), ("sensor", "sensor.sync.status"), ("input", "input.get.focus"),
            ("input", "input.keymap.get"), ("input", "input.stats"), ("camera", "camera.list"), ("camera", "camera.status"),
            ("audio", "audio.status"), ("capture", "capture.status"), ("discovery", "discovery.list"), ("discovery", "discovery.known"),
            ("auth", "auth.keys.list"), ("files", "files.list"), ("files", "files.storage"), ("log", "log.list"),
            ("bt", "bt.status")]
    bad = []
    for obj, meth in safe:
        code, r = call(token, obj, meth, junk, timeout=20)
        if code >= 500 or code == 0:
            bad.append("%s.%s→%s" % (obj, meth, code))
    check("null / list / object / float values in unknown arguments on %d read methods: nothing 5xx" % len(safe), not bad, bad)
    code, r = call(token, "system", "sys.info", {"cams": [0, None]})
    check("null inside a list → 400", code == 400, (code, r))

    tok = token
    for label, raw, want in (("deeply nested JSON (1500 levels)", b"[" * 1500 + b"]" * 1500, 400),
                             ("deeply nested JSON (40 levels)", b"[" * 40 + b"]" * 40, 400),
                             ("nesting inside a string is not nesting",
                              json.dumps({"object": "regoggles.system", "method": "sys.info",
                                          "args": {"s": "[" * 500}}).encode(), 200),
                             ("binary garbage", b"\xff\xfe\x00garbage", 400),
                             ("a JSON array as the body", b"[1,2,3]", 400),
                             ("null as the body", b"null", 400),
                             ("empty body", b"", 400),
                             ("truncated JSON", b'{"object": "regoggles.system", "method": ', 400)):
        t = time.time()
        code, body = rest("POST", "/v1/call", raw_body=raw, token=tok)
        check("%s → %d" % (label, want), code == want and time.time() - t < 5, (code, str(body)[:60]))
    big = json.dumps({"object": "regoggles.system", "method": "sys.info",
                      "args": {"pad": "x" * (200 * 1024)}}).encode()
    t = time.time()
    code, body = rest("POST", "/v1/call", raw_body=big, token=tok)
    check("200 KiB body → answered (%d, %.1fs)" % (code, time.time() - t), code in (200, 400, 413) and time.time() - t < 5)
    big = json.dumps({"object": "regoggles.system", "method": "sys.info",
                      "args": {"pad": "x" * (2 * 1024 * 1024)}}).encode()
    t = time.time()
    code, body = rest("POST", "/v1/call", raw_body=big, token=tok)
    check("2 MiB body → 413 (%.1fs)" % (time.time() - t), code == 413 and time.time() - t < 5, code)
    many = json.dumps({"object": "regoggles.system", "method": "sys.info",
                       "args": {("k%05d" % i): i for i in range(20000)}}).encode()
    t = time.time()
    code, body = rest("POST", "/v1/call", raw_body=many, token=tok)
    check("20 000 argument keys → answered (%d, %.1fs)" % (code, time.time() - t), code in (200, 400, 413) and time.time() - t < 10)
    code, body = rest("POST", "/v1/call", {"object": "regoggles.system", "method": "sys.info",
                                           "args": {"emoji": "📷", "nested": {"a": [1, {"b": "x"}]}}}, token=tok)
    check("unicode and nesting in args → 200", code == 200, (code, str(body)[:50]))
    for label, obj, meth in (("path in the object", "regoggles.system/../x", "sys.info"),
                             ("semicolon in the method", "regoggles.system", "sys.info;rm -rf /"),
                             ("empty method", "regoggles.system", ""),
                             ("object without the prefix", "system", "sys.info"),
                             ("object as a number", 5, "sys.info")):
        code, body = rest("POST", "/v1/call", {"object": obj, "method": meth}, token=tok)
        check("%s → 4xx" % label, 400 <= code < 500, (code, str(body)[:60]))
    code, body = rest("GET", "/v1/call", token=tok)
    check("GET /v1/call → 405 (no such method on the route)", code == 405, code)
    code, body = rest("POST", "/v1/call?token=" + tok, {"object": "regoggles.system", "method": "sys.info"})
    check("token in the query string works too", code == 200, code)
    code, body = rest("POST", "/v1/call", raw_body=json.dumps({"object": "regoggles.system", "method": "sys.info"}).encode(), token=tok)
    check("no Content-Type, valid JSON → accepted", code == 200, code)


class WS:
    def __init__(self, path):
        key = base64.b64encode(os.urandom(16)).decode()
        self.s = socket.create_connection((HOST, 80), timeout=8)
        self.s.sendall(("GET %s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                        "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n" % (path, HOST, key)).encode())
        buf = b""
        while b"\r\n\r\n" not in buf:
            chunk = self.s.recv(4096)
            if not chunk:
                raise RuntimeError("closed during handshake")
            buf += chunk
        head, _, self.buf = buf.partition(b"\r\n\r\n")
        self.status = head.split(b"\r\n")[0].decode()
        if "101" not in self.status:
            raise RuntimeError(self.status)

    def recv_text(self, timeout):
        self.s.settimeout(timeout)
        while True:
            b = self.buf
            if len(b) >= 2:
                op = b[0] & 0xF
                ln, off = b[1] & 0x7F, 2
                if ln == 126:
                    ln, off = (int.from_bytes(b[2:4], "big"), 4) if len(b) >= 4 else (-1, 2)
                elif ln == 127:
                    ln, off = (int.from_bytes(b[2:10], "big"), 10) if len(b) >= 10 else (-1, 2)
                if ln >= 0 and len(b) >= off + ln:
                    payload, self.buf = b[off:off + ln], b[off + ln:]
                    if op == 1:
                        return payload.decode(errors="replace")
                    if op == 8:
                        raise RuntimeError("ws closed by server")
            chunk = self.s.recv(4096)
            if not chunk:
                raise RuntimeError("ws eof")
            self.buf += chunk

    def close(self):
        try:
            self.s.close()
        except OSError:
            pass


def main():
    before = pids()
    code, body = call(None, "auth", "auth.login", {"user": USER, "password": PASSWORD})
    token = body.get("token") if isinstance(body, dict) else None
    check("login", bool(token), body)
    t = time.time()
    call(token, "system", "sys.info")
    base_ms = (time.time() - t) * 1000
    if token:
        concurrency(token)
        boundaries(token)
    after = pids()
    check("every daemon kept its pid through all of this",
          all(before[k] == after[k] and after[k] for k in before),
          {k: (before[k], after[k]) for k in before if before[k] != after[k]})
    time.sleep(1)
    t = time.time()
    code, _ = call(token, "system", "sys.info")
    ms = (time.time() - t) * 1000
    check("sys.info as fast as before (%.0f ms before, %.0f ms after)" % (base_ms, ms),
          code == 200 and ms < max(500, base_ms * 4), "%.0f ms" % ms)

    fails = [r for r in RESULTS if not r[1]]
    print("\n==== %d checks, %d passed, %d failed (%.0fs) ====" %
          (len(RESULTS), len(RESULTS) - len(fails), len(fails), time.time() - T0))
    for name, _, detail in fails:
        print("  FAIL %s | %s" % (name, detail[:140]))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
