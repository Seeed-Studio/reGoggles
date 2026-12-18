#!/usr/bin/env python3
"""events — live event stream from the bus (Ctrl-C to stop).

Every service publishes state changes as ubus events; on-device apps
consume them with the same SDK iterator the console uses:
    python3 /usr/share/regoggles/examples/events.py
"""
from regoggles import Client

c = Client()
print("listening for events (ota.progress, net.*, thermal.*, ...)...")
for name, data in c.events():
    print(name, data)
