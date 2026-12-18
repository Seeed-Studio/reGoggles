#!/usr/bin/env python3
"""WQ firmware OTA check against the real glasses, through the one RPC.

Runs where the glasses are reachable over HTTP (the jump host):

  python3 wq-ota-check.py --host 192.168.9.1 --image fota-inner.bin
                          [--cancel-at 12] [--commit]
  AP-mode board behind adb: `adb forward tcp:18080 tcp:80` there, then
  `--host 127.0.0.1 --port 18080`.

Default is the NON-destructive run: the image is uploaded (byte route),
ota.wq.install starts a real OTA session (QUERY -> stale-session abort ->
BEGIN -> fragment batches) and ota.cancel aborts it at `cancel-at` %,
so the WQ keeps its running firmware. `--commit` runs the real thing:
after COMMIT otad asks the WQ to reset (SYS_RESET): the WQ switches to
the new image and, being the board's power authority, takes the glasses
down with it (30-90 s); the script waits for them and reads the final
state. Which WQ build runs afterwards is checked over its debug serial
(`rg_build`), not from here.
Exit code 0 iff every check passed.
"""
import argparse
import http.client
import json
import os
import sys
import time

RESULTS = []


def check(name, ok, detail=""):
    RESULTS.append((name, bool(ok), str(detail)[:140]))
    print("%s %-54s %s" % ("PASS" if ok else "FAIL", name, str(detail)[:140]), flush=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="192.168.9.1")
    ap.add_argument("--port", type=int, default=80, help="adb-forward bench: 18080")
    ap.add_argument("--user", default="root")
    ap.add_argument("--password", default=os.environ.get("RG_PW", ""))
    ap.add_argument("--image", required=True, help="inner FOTA image (magic 0xABCD6543)")
    ap.add_argument("--cancel-at", type=int, default=12)
    ap.add_argument("--commit", action="store_true")
    a = ap.parse_args()
    if not a.password:
        ap.error("set RG_PW to the glasses root password (bench-local, never in the file)")
    tok = ""

    def req(method, path, body=None, raw=None, ctype=None):
        c = http.client.HTTPConnection(a.host, a.port, timeout=15)
        h = {}
        if tok:
            h["Authorization"] = "Bearer " + tok
        if body is not None:
            raw = json.dumps(body).encode()
            h["Content-Type"] = "application/json"
        elif ctype:
            h["Content-Type"] = ctype
        c.request(method, path, body=raw, headers=h)
        r = c.getresponse()
        data = r.read()
        c.close()
        return r.status, data

    def call(method, args=None, obj="ota"):
        # 0 = the glasses are not answering (they power-cycle after a WQ commit)
        try:
            st, data = req("POST", "/v1/call", {"object": "regoggles." + obj, "method": method, "args": args or {}})
            j = json.loads(data)
        except (OSError, ValueError, http.client.HTTPException) as e:
            return 0, {"error": "E_LINK", "message": "%s" % e}
        return st, (j.get("result") if st == 200 else j)

    def login():
        nonlocal tok
        for _ in range(90):
            try:
                st, data = req("POST", "/v1/call", {"object": "regoggles.auth", "method": "auth.login",
                                                    "args": {"user": a.user, "password": a.password}})
                tok = (json.loads(data).get("result") or {}).get("token", "")
                if tok:
                    return True
            except (OSError, ValueError, http.client.HTTPException):
                pass
            time.sleep(2)
        return False

    st, data = req("POST", "/v1/call", {"object": "regoggles.auth", "method": "auth.login",
                                        "args": {"user": a.user, "password": a.password}})
    tok = (json.loads(data).get("result") or {}).get("token", "")
    check("login", bool(tok), st)
    gone = False                     # link lost while committing (board power-cycled)

    st, s = call("ota.wq.status")
    check("ota.wq.status via /v1/call", st == 200 and s.get("present") is True and s.get("link") == "ok", (st, {k: s.get(k) for k in ("present", "link", "state", "durable_offset", "max_fragment_len", "max_pages_per_batch")} if isinstance(s, dict) else s))
    check("status: WQ reports the link parameters (frag 448, 16 pages/batch)", s.get("max_fragment_len") == 448 and s.get("max_pages_per_batch") == 16, (s.get("max_fragment_len"), s.get("max_pages_per_batch")))
    check("status: install block present", isinstance(s.get("install"), dict) and "state" in s["install"], s.get("install"))

    st, r = call("ota.wq.install", {"path": "/nonexistent.bin"})
    check("ota.wq.install bad path → 400", st == 400 and r.get("error") == "E_INVAL", (st, r))

    img = open(a.image, "rb").read()
    check("image has the FOTA magic (0xABCD6543 LE)", img[:4] == b"\x43\x65\xcd\xab", img[:4].hex())
    st, data = req("POST", "/v1/ota/upload?name=wq-fota.bin", raw=img, ctype="application/octet-stream")
    up = json.loads(data)
    check("upload byte route → staged path", st == 202 and up.get("size") == len(img), (st, up.get("path"), up.get("size")))
    path = up.get("path", "")

    st, r = call("ota.wq.install", {"path": path})
    check("ota.wq.install → accepted", st == 200 and r.get("accepted") is True and r.get("target") == "wq" and r.get("size") == len(img), (st, r))
    iid = r.get("install_id", 0)
    st, r2 = call("ota.wq.install", {"path": path})
    check("second install while running → 409", st == 409, (st, r2))

    t0 = time.time()
    last = None
    maxpct = 0
    cancelled = False
    outcome = None
    while time.time() - t0 < 240:
        st, s = call("ota.wq.status")
        if st == 0:
            # the WQ power-cycles the board once COMMIT is through: otad goes down with it
            if a.commit and last is not None and last[2] == "commit":
                gone = True
                print("   t=%4.0fs  glasses went away (power-cycled by the WQ)" % (time.time() - t0), flush=True)
                break
            check("glasses keep answering during the install", False, s.get("message"))
            break
        ins = s.get("install", {})
        cur = (ins.get("state"), ins.get("pct"), ins.get("stage"))
        if cur != last:
            print("   t=%4.0fs  %s pct=%s stage=%s  wq: state=%s off=%s" % (time.time() - t0, cur[0], cur[1], cur[2], s.get("state"), s.get("durable_offset")), flush=True)
            last = cur
        maxpct = max(maxpct, ins.get("pct", 0))
        if ins.get("state") == "installing" and not a.commit and maxpct >= a.cancel_at and not cancelled:
            st, c = call("ota.cancel", {"install_id": iid})
            check("ota.cancel on the WQ install → accepted", st == 200 and c.get("cancelled") == 1, (st, c))
            cancelled = True
        if ins.get("state") in ("done", "failed"):
            outcome = ins
            break
        time.sleep(1)

    if a.commit:
        check("install reached commit", (outcome is not None and outcome.get("state") == "done") or gone,
              outcome if outcome is not None else "otad went down with the board at stage %s" % (last[2] if last else "?"))
        # otad asks the WQ to reset about a second after reporting done; the
        # WQ is the board's power authority, so the glasses go away with it
        down = gone
        t1 = time.time()
        while not down and time.time() - t1 < 20:
            st, _ = call("ota.wq.status")
            down = st == 0
            time.sleep(0.5)
        check("board power-cycled by the WQ reset", down,
              "went away %.0f s after done" % (time.time() - t1) if down else "still up after 20 s")
        check("glasses back within 3 min", login())
        st, s = call("ota.wq.status")
        check("WQ link back, session idle after the boot confirm",
              st == 200 and isinstance(s, dict) and s.get("link") == "ok" and s.get("state") == 0,
              (st, {k: s.get(k) for k in ("link", "state", "transfer_id", "durable_offset")} if isinstance(s, dict) else s))
        ins = s.get("install", {}) if isinstance(s, dict) else {}
        check("install recorded as committed across the power cycle", ins.get("state") == "done", ins)
    else:
        check("upload progressed past %d%% before the cancel" % a.cancel_at, maxpct >= a.cancel_at, "max %d%%" % maxpct)
        check("cancelled install ends as failed/cancelled", outcome is not None and outcome.get("state") == "failed" and "cancel" in (outcome.get("error") or ""), outcome)
        st, s = call("ota.wq.status")
        check("WQ session cleared after ABORT (state back to idle)", s.get("state") in (0, 2) and s.get("transfer_id") == 0, (s.get("state"), s.get("transfer_id")))

    fails = [x for x in RESULTS if not x[1]]
    print("\n=== %d checks, %d passed, %d failed ===" % (len(RESULTS), len(RESULTS) - len(fails), len(fails)))
    for x in fails:
        print("   FAIL", x[0], "|", x[2])
    return 0 if not fails else 1


if __name__ == "__main__":
    sys.exit(main())
