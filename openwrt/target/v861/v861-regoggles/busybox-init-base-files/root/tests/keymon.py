#!/usr/bin/python3
# keymon — WQ7036 key-pattern monitor.
# The busybox init has no udev: /dev/input/event* nodes do not exist.
# This creates them from sysfs (major:minor) then prints every key
# event. The wq7036 driver maps each physical key to THREE input codes
# (single / double / long, judged V881-side).
# rv64 input_event: { i64 sec; i64 usec; u16 type; u16 code; i32 value } = 24 B
import glob
import os
import select
import signal
import stat
import struct
import sys

KEYNAMES = {
    114: "VOLUMEDOWN", 115: "VOLUMEUP", 113: "MUTE",
    163: "NEXTSONG", 165: "PREVIOUSSONG",
    116: "POWER", 143: "WAKEUP", 205: "SUSPEND",
}
VAL = {0: "release", 1: "press", 2: "repeat"}

def die(*a):
    print("\rbye")
    sys.exit(0)

signal.signal(signal.SIGINT, die)
signal.signal(signal.SIGTERM, die)

# create missing /dev/input/event* from sysfs
os.makedirs("/dev/input", exist_ok=True)
made = 0
for ev in glob.glob("/sys/class/input/input*/event*"):
    dev = os.path.basename(ev)
    path = "/dev/input/" + dev
    if os.path.exists(path):
        continue
    try:
        majmin = open(ev + "/dev").read().strip()
        major, minor = majmin.split(":")
        os.mknod(path, 0o660 | stat.S_IFCHR, os.makedev(int(major), int(minor)))
        made += 1
    except OSError:
        pass

devs = []
for inp in sorted(glob.glob("/sys/class/input/input*")):
    try:
        name = open(inp + "/name").read().strip()
    except OSError:
        continue
    if "wq7036-keys" not in name:
        continue
    for ev in glob.glob(inp + "/event*"):
        dev = "/dev/input/" + os.path.basename(ev)
        try:
            devs.append((open(dev, "rb", buffering=0), dev, name))
        except OSError as e:
            print("open", dev, "failed:", e)

if not devs:
    print("no wq7036-keys input devices (link up? /sys/class/input/input*/name)")
    sys.exit(1)

print("created", made, "node(s); monitoring:",
      ", ".join(f"{d}({n})" for _, d, n in devs), "- Ctrl+C stops")
poll = select.poll()
for f, d, n in devs:
    poll.register(f, select.POLLIN)

while True:
    for fd, _ in poll.poll(500):
        for f, d, n in devs:
            if f.fileno() == fd:
                ev = f.read(24)
                if len(ev) < 24:
                    continue
                sec, usec, t, code, val = struct.unpack("<qqHHi", ev)
                if t == 1:  # EV_KEY
                    print(f"{sec}.{usec:06d} {n} {KEYNAMES.get(code, f'KEY{code}')} {VAL.get(val, val)}", flush=True)
