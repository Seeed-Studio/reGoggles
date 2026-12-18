#!/usr/bin/env python3
"""samd21_ota_badimage.py — make a CRC-valid but code-broken slot image.

The rollback drill (plan: doc/mcu/02 T4) needs an image that passes every
transport gate (size, vector table in the right slot, CRC32 over the exact
bytes sent) yet never runs: the patch zeroes the first instructions of
Reset_Handler, so the app dies before setup() reaches its boot confirm —
which is exactly what arms the bootloader's bootlimit rollback.

Usage: samd21_ota_badimage.py <slot-image.bin> <bad-image.bin>
"""
import struct
import sys

SLOT_BASES = ((0x00006000, 0x1A000), (0x00020000, 0x1A000))  # SPEC §6.1


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 1
    src, dst = sys.argv[1:3]
    d = bytearray(open(src, "rb").read())
    if len(d) < 0x140:
        print("image too small to patch")
        return 1
    sp, pc = struct.unpack("<II", d[:8])
    if not (0x20000000 <= sp <= 0x20008000):
        print("source image is not a slot image (SP %08x)" % sp)
        return 1
    off = None
    for base, size in SLOT_BASES:
        if base <= pc < base + size:
            off = (pc - base) & ~1
            break
    if off is None:
        print("reset vector %08x outside both slots" % pc)
        return 1
    lo, hi = max(16, off - 8), min(len(d), off + 72)
    for i in range(lo, hi):
        d[i] = 0
    open(dst, "wb").write(bytes(d))
    print("patched %d bytes at image offset 0x%x (Reset_Handler @ 0x%x, image kept %d B)"
          % (hi - lo, lo, off, len(d)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
