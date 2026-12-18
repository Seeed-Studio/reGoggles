#!/usr/bin/env python3
"""The 60-second tour over Wi-Fi (HTTP): install `regoggles` from the checkout
(pip install packages/regoggles), then

    RG_HOST=192.168.9.1 RG_PW=<root password> python3 http_tour.py
"""
import os
from regoggles import Client

c = Client(host=os.environ["RG_HOST"])          # POST /v1/call, WebSocket /v1/events
c.login("root", os.environ["RG_PW"])            # auth.login: every later call carries the token

info = c.system.sys_info()
print("device :", info.get("model"), "| fw", info.get("fw_version"), "| uptime", info.get("uptime_s"), "s")
print("wifi   :", c.network.wifi_status().get("ssid"), c.network.wifi_status().get("ip"))
print("health :", c.system.sys_health().get("level"))
print("capture:", c.capture.capture_status().get("state") or "idle")
for r in c.files.files_list(limit=3).get("recordings", []):
    print("file   :", r.get("id"), r.get("types"), r.get("duration_s"), "s")
m = c.api.api_manifest()                        # what this firmware can do
print("api    :", m.get("api_version"), "|", len((m.get("api") or {}).get("objects", {})), "objects")
