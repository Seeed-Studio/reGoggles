#!/usr/bin/python3
# term.py — poor-man's minicom for the bench (no terminal app in the image).
# Relay stdin <-> serial port in raw mode. Run from an interactive adb shell.
#   usage: term.py [/dev/ttyS2] [1500000]
# Exit: Ctrl-] (0x1d) or Ctrl-C.
import os
import select
import sys
import termios

port = sys.argv[1] if len(sys.argv) > 1 else "/dev/ttyS2"
baud = sys.argv[2] if len(sys.argv) > 2 else "1500000"

# port line settings via termios directly (busybox here has no stty applet)
fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
speed = getattr(termios, "B" + baud, None)
if speed is None:
    print(f"unsupported baud {baud}", file=sys.stderr)
    sys.exit(1)
attrs = termios.tcgetattr(fd)
attrs[0] = 0                                   # iflag: raw
attrs[1] = 0                                   # oflag
attrs[2] = termios.CS8 | termios.CLOCAL | termios.CREAD
attrs[3] = 0                                   # lflag: raw
attrs[4] = speed
attrs[5] = speed
termios.tcsetattr(fd, termios.TCSANOW, attrs)
termios.tcflush(fd, termios.TCIOFLUSH)
stdin_attrs = None
try:
    stdin_attrs = termios.tcgetattr(0)
except termios.error:
    print("(stdin not a tty — receive-only mode)", file=sys.stderr)
if stdin_attrs:
    termiosAttrs = list(stdin_attrs)
# raw stdin: no isig/no echo/no canonical
termiosAttrs[0] &= ~(termios.IGNBRK | termios.BRKINT | termios.PARMRK | termios.ISTRIP
                     | termios.INLCR | termios.IGNCR | termios.ICRNL | termios.IXON)
termiosAttrs[1] &= ~termios.OPOST
termiosAttrs[3] &= ~(termios.ECHO | termios.ECHONL | termios.ICANON
                     | termios.ISIG | termios.IEXTEN)
termios.tcsetattr(0, termios.TCSANOW, termiosAttrs)

print(f"--- {port} @ {baud} 8N1 raw | Ctrl-] to exit ---", file=sys.stderr, flush=True)
try:
    while True:
        r, _, _ = select.select([0, fd], [], [], 0.2)
        if 0 in r:
            d = os.read(0, 1024)
            if b"\x1d" in d:  # Ctrl-]
                break
            if d:
                os.write(fd, d)
        if fd in r:
            d = os.read(fd, 8192)
            if d:
                os.write(1, d)
except KeyboardInterrupt:
    pass
finally:
    if stdin_attrs:
        termios.tcsetattr(0, termios.TCSADRAIN, stdin_attrs)
    os.close(fd)
