#!/usr/bin/env python3
"""hello — the 60-second tour of on-device app development.

Run on the glasses (ssh root@<board-ip>):
    python3 /usr/share/regoggles/examples/hello.py

Everything the device can do is one SDK call away; namespaces mirror
the regoggles.* ubus objects and method names carry their prefix
(c.system.sys_info() -> regoggles.system / sys.info).
"""
from regoggles import Client

c = Client()          # on-device: talks to ubus directly

info = c.system.sys_info()
print("device  :", info.get("model"), "| fw", info.get("fw_version"),
      "| slot", info.get("slot"), "| uptime", info.get("uptime_s"), "s")
print("cpu     :", c.system.sys_temp().get("cpu"), "degC")

wifi = c.network.wifi_status()
print("wifi    :", wifi.get("mode"), wifi.get("ssid"), wifi.get("ip"))

for d in c.discovery.discovery_list().get("devices", []):
    print("peer    :", d.get("instance"), d.get("ip"),
          "known" if d.get("known") else "new")
