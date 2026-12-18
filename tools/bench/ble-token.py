#!/usr/bin/env python3
"""ble-token.py — the paired-device token over the Bluetooth pipe.

Runs on a host with bleak installed, with tools/bench/ble-fulltest.py next
to it (imports Pipe), like ble-api.py:

  python3 ble-token.py [--addr AA:BB:..] [--http 192.168.9.1:80]
                                   [--forget]

  1. POST /v1/call auth.token.issue over the pipe -> {token, user, role}
  2. the token over HTTP (Wi-Fi): sys.info -> 200 (operator), an admin-only
     method -> 403, auth.token.issue over HTTP -> 403 (pipe only)
  3. --forget: bt.devices.forget {confirm:true} over the pipe -> the token
     is dead over HTTP (401). This drops the pairing too: re-pair afterwards.
Exit 0 when every step holds.
"""
import argparse
import asyncio
import importlib.util
import json
import pathlib
import subprocess
import sys
import time
import urllib.error
import urllib.request

from bleak import BleakClient, BleakScanner  # noqa: E402

_spec = importlib.util.spec_from_file_location(
    "ble_fulltest", pathlib.Path(__file__).with_name("ble-fulltest.py"))
_ft = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_ft)
Pipe, FF11, FF13, FF12 = _ft.Pipe, _ft.FF11, _ft.FF13, _ft.FF12

RESULTS = []


def check(name, ok, detail=""):
    RESULTS.append((name, bool(ok), str(detail)))
    print("%s %-58s %s" % ("PASS" if ok else "FAIL", name, str(detail)[:100] if detail else ""), flush=True)


def http(hostport, token, obj, method, args=None):
    body = json.dumps({"object": "regoggles." + obj, "method": method, "args": args or {}}).encode()
    h = {"Content-Type": "application/json"}
    if token:
        h["Authorization"] = "Bearer " + token
    req = urllib.request.Request("http://%s/v1/call" % hostport, body, h)
    try:
        with urllib.request.urlopen(req, timeout=20) as r:
            return r.status, json.loads(r.read().decode())
    except urllib.error.HTTPError as e:
        try:
            return e.code, json.loads(e.read().decode())
        except Exception:
            return e.code, {}


async def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--addr", default=None)
    ap.add_argument("--http", default="192.168.9.1:80", help="the glasses over Wi-Fi (host:port)")
    ap.add_argument("--forget", action="store_true", help="end with bt.devices.forget (drops the pairing)")
    a = ap.parse_args()

    addr = a.addr
    if not addr:
        devs = await BleakScanner.discover(timeout=10)
        hits = [d for d in devs if (d.name or "").lower().startswith("regoggles")]
        if not hits:
            check("scan finds the glasses (reGoggles-*)", False)
            return 1
        addr = hits[0].address
    info = subprocess.run(["bluetoothctl", "info", addr], capture_output=True, text=True).stdout
    bond = " ".join(l.strip() for l in info.splitlines() if l.strip().startswith(("Paired", "Bonded")))
    print("   %s  bond on this host: %s" % (addr, bond or "none"))
    p = Pipe(addr)
    try:
        await p.connect()
    except Exception as e:
        check("GATT connect", False, repr(e)[:100])
        return 1
    check("GATT connect + notify", True)

    r = await p.req("POST /v1/call", {"object": "regoggles.auth", "method": "auth.token.issue", "args": {}})
    tok = (r.get("result") or {}).get("token") if r.get("code") == 0 else None
    check("auth.token.issue over the pipe -> token", bool(tok), {k: v for k, v in (r.get("result") or {}).items() if k != "token"})
    if not tok:
        return 1
    check("reply: user paired, role operator, expires_in 0",
          (r["result"].get("user"), r["result"].get("role"), r["result"].get("expires_in")) == ("paired", "operator", 0))
    check("token is 32 hex chars", len(tok) == 32 and all(c in "0123456789abcdef" for c in tok), len(tok))

    st, body = http(a.http, tok, "system", "sys.info")
    check("token over HTTP: sys.info -> 200", st == 200, (st, body.get("error")))
    st, body = http(a.http, tok, "auth", "auth.keys.list")
    check("token over HTTP: admin-only auth.keys.list -> 403", st == 403, (st, body.get("message")))
    st, body = http(a.http, tok, "auth", "auth.token.issue")
    check("auth.token.issue over HTTP -> 403 (pipe only)", st == 403, (st, body.get("message")))
    st, body = http(a.http, None, "auth", "auth.token.list")
    print("   auth.token.list without a token: %s %s" % (st, body))

    if a.forget:
        r = await p.req("POST /v1/call", {"object": "regoggles.bt", "method": "bt.devices.forget",
                                           "args": {"confirm": True}}, timeout=30)
        check("bt.devices.forget over the pipe -> accepted", r.get("code") == 0 and (r.get("result") or {}).get("accepted"),
              r.get("result") or r)
        print("   tokens_revoked: %s" % ((r.get("result") or {}).get("tokens_revoked")))
        time.sleep(1)
        st, body = http(a.http, tok, "system", "sys.info")
        check("the same token over HTTP after forget -> 401", st == 401, (st, body.get("message")))

    try:
        await p.cl.disconnect()
    except Exception:
        pass
    failed = [n for n, ok, _ in RESULTS if not ok]
    print("\n==== %d checks, %d passed, %d failed ====" % (len(RESULTS), len(RESULTS) - len(failed), len(failed)))
    for n in failed:
        print("   FAIL", n)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(asyncio.run(main()))
