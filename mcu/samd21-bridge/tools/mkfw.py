#!/usr/bin/env python3
"""mkfw.py — pack the two slot images of one build into the module's firmware
package, the single file the host installs (otad ota.samd21.install takes
the image of the inactive slot from it).

Usage: mkfw.py --build 0x26121401 --a .pio/build/app/firmware.bin
               --b .pio/build/app_b/firmware.bin [--out samd21-fw-26121401-dual.bin]

Package layout (little endian): magic "S21D" u32, layout u16 = 1, header
size u16 = 32, build id u32, slot A image offset and length u32 x2, slot B
the same, CRC32 of the first 28 bytes u32; then the two images. The build id
is the RG_BUILD_ID both images were compiled with (platformio.ini).
"""
import argparse
import os
import struct
import sys
import zlib

MAGIC = 0x44313253      # "S21D"
LAYOUT = 1
HDR_SIZE = 32
SRAM = (0x20000000, 0x20008000)
SLOTS = {"A": (0x00006000, 0x1A000), "B": (0x00020000, 0x1A000)}


def check_image(slot, data):
    base, size = SLOTS[slot]
    if not 8 <= len(data) <= size:
        sys.exit("slot %s image is %d bytes, must be 8..%d" % (slot, len(data), size))
    sp, pc = struct.unpack("<II", data[:8])
    if not SRAM[0] <= sp <= SRAM[1]:
        sys.exit("slot %s image: initial SP %08x is not in SRAM" % (slot, sp))
    if not base <= pc < base + size:
        sys.exit("slot %s image: reset vector %08x points outside slot %s "
                 "(built with the wrong env?)" % (slot, pc, slot))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--build", required=True, help="RG_BUILD_ID of both images, e.g. 0x26121401")
    ap.add_argument("--a", required=True, help="slot A image (env:app, linked at 0x6000)")
    ap.add_argument("--b", required=True, help="slot B image (env:app_b, linked at 0x20000)")
    ap.add_argument("--out", help="default: samd21-fw-<build>-dual.bin in the current directory")
    a = ap.parse_args()

    build = int(a.build, 16)
    ia = open(a.a, "rb").read()
    ib = open(a.b, "rb").read()
    check_image("A", ia)
    check_image("B", ib)
    hdr = struct.pack("<IHHIIIII", MAGIC, LAYOUT, HDR_SIZE, build,
                      HDR_SIZE, len(ia), HDR_SIZE + len(ia), len(ib))
    hdr += struct.pack("<I", zlib.crc32(hdr) & 0xFFFFFFFF)
    assert len(hdr) == HDR_SIZE
    out = a.out or "samd21-fw-%08x-dual.bin" % build
    with open(out, "wb") as f:
        f.write(hdr + ia + ib)
    print("build %08x: slot A %d B, slot B %d B -> %s (%d B)" % (
        build, len(ia), len(ib), out, os.path.getsize(out)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
