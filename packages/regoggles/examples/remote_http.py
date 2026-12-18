#!/usr/bin/env python3
"""Remote HTTP/WS SDK example — runs on any workstation or jump host.

  PYTHONPATH=packages/regoggles/src RG_PW=<password> \
      python3 packages/regoggles/examples/remote_http.py --host 192.168.9.1
"""
from __future__ import annotations

import argparse
import os
import tempfile

from regoggles import Client


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="192.168.9.1")
    ap.add_argument("--user", default="root")
    ap.add_argument("--password", default=os.environ.get("RG_PW", ""))
    a = ap.parse_args()

    g = Client(host=a.host, timeout=20.0)
    g.login(a.user, a.password)
    info = g.system.sys_info()
    print("device:", info.get("model"), info.get("fw_version"), info.get("serial"))
    print("thermal:", g.system.sys_thermal().get("enabled"), g.system.sys_thermal().get("level"))
    print("cameras:", [(c["id"], c["present"], len(c.get("modes", []))) for c in g.camera.camera_list()["cameras"]])
    print("tof:", g.tof.tof_status().get("state"))
    print("storage:", g.files.files_storage())
    with tempfile.NamedTemporaryFile(suffix=".zip") as f:
        n = g.download_support_bundle(f.name)
        print("support bundle:", n, "bytes")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
