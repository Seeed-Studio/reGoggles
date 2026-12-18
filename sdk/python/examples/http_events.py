#!/usr/bin/env python3
"""Events over the WebSocket: same {"event","data"} envelopes as BLE.

    RG_HOST=192.168.9.1 RG_PW=<root password> python3 http_events.py
"""
import itertools
import os
from regoggles import Client

c = Client(host=os.environ["RG_HOST"])
c.login("root", os.environ["RG_PW"])
# the stream blocks until events come (sys.stats every 3 s keeps it alive);
# take the first 4 and leave
for ev in itertools.islice(c.events("bt.*,sys.stats"), 4):
    print(ev["event"], ev["data"])
