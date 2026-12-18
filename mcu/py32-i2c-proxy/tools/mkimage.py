#!/usr/bin/env python3
"""mkimage.py — pack the PY32 bridge firmware.

    mkimage.py pack --version 0x50 --build 0x1a2b3c4d --boot build/boot.bin \
                    --a build/app_a.bin --b build/app_b.bin --out build/py32-fw-50
    mkimage.py slot --version 0x51 --build 0x... --slot a --app build/app.bin --out FILE.img
    mkimage.py mutate --in FILE.img --wrong-slot b --out FILE.img
    mkimage.py mutate --in FILE.img --bad-crc --out FILE.img

pack writes   PREFIX-a.img / PREFIX-b.img   slot images (header + application)
              PREFIX-dual.bin               both slot images behind one header:
                                           the file the image ships and the host sends
              PREFIX-prod.bin               bootloader + slot A + first metadata
                                           record: the SWD first flash at 0x08000000
All constants come from src/py32_proto.h.
"""
import argparse
import re
import struct
import sys
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
PROTO = HERE.parent / "src" / "py32_proto.h"


def proto_defs():
    defs = {}
    for line in PROTO.read_text().splitlines():
        m = re.match(r"\s*#define\s+(PY32_[A-Z0-9_]+)\s+(.+?)(?:/\*.*)?$", line)
        if m:
            try:
                defs[m.group(1)] = int(m.group(2).strip().rstrip("uU"), 0)
            except ValueError:
                pass
    return defs


D = proto_defs()


def crc16(data):
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) if (crc & 0x8000) else (crc << 1)
            crc &= 0xFFFF
    return crc


def slot_base(slot):
    return D["PY32_SLOT_B_BASE"] if slot == "b" else D["PY32_SLOT_A_BASE"]


def slot_image(slot, payload, version, build):
    base = slot_base(slot)
    body = struct.pack("<IHBBI", D["PY32_IMG_MAGIC"], D["PY32_IMG_LAYOUT"], version, 0, build)
    body += struct.pack("<III", base + D["PY32_HDR_SIZE"], len(payload), zlib.crc32(payload))
    assert len(body) == 24                 # struct py32_img_hdr up to hdr_crc
    image = body + struct.pack("<I", zlib.crc32(body))
    image = image.ljust(D["PY32_HDR_SIZE"], b"\xff")
    assert len(image) == D["PY32_HDR_SIZE"]
    if len(payload) + len(image) > D["PY32_SLOT_SIZE"]:
        sys.exit("application too large for a slot: %d bytes" % len(payload))
    return image + payload


def meta_record():
    """First record: slot A active, confirmed. Layout mirrors struct py32_meta."""
    rec = struct.pack("<HBBHBBBB", D["PY32_META_MAGIC"], D["PY32_META_LAYOUT"], 0, 1,
                      D["PY32_STATE_NORMAL"], 0, D["PY32_REQ_NONE"], 1)
    rec += struct.pack("<H", crc16(rec))
    assert len(rec) == 12
    return rec.ljust(D["PY32_PAGE_SIZE"], b"\xff")


def cmd_pack(a):
    boot = Path(a.boot).read_bytes()
    pa = Path(a.a).read_bytes()
    pb = Path(a.b).read_bytes()
    version = int(a.version, 0)
    build = int(a.build, 0)
    ia = slot_image("a", pa, version, build)
    ib = slot_image("b", pb, version, build)
    out = Path(a.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    Path(str(out) + "-a.img").write_bytes(ia)
    Path(str(out) + "-b.img").write_bytes(ib)

    ct = struct.pack("<IBBHI", D["PY32_CT_MAGIC"], version, D["PY32_IMG_LAYOUT"], 0, build)
    a_off = D["PY32_CT_HDR_SIZE"]
    b_off = a_off + len(ia)
    ct += struct.pack("<IIII", a_off, len(ia), b_off, len(ib))
    assert len(ct) == D["PY32_CT_HDR_SIZE"]
    Path(str(out) + "-dual.bin").write_bytes(ct + ia + ib)

    if len(boot) > D["PY32_BOOT_SIZE"]:
        sys.exit("bootloader too large: %d bytes" % len(boot))
    prod = boot.ljust(D["PY32_SLOT_A_BASE"] - D["PY32_FLASH_BASE"], b"\xff")
    prod += ia
    prod = prod.ljust(D["PY32_META0_ADDR"] - D["PY32_FLASH_BASE"], b"\xff")
    prod += meta_record()
    Path(str(out) + "-prod.bin").write_bytes(prod)
    print("boot %d B, app %d B, images %d B each, prod %d B -> %s-{a,b}.img -dual.bin -prod.bin"
          % (len(boot), len(pa), len(ia), len(prod), out))


def cmd_slot(a):
    payload = Path(a.app).read_bytes()
    img = slot_image(a.slot, payload, int(a.version, 0), int(a.build, 0))
    Path(a.out).write_bytes(img)
    print("%s: %d B" % (a.out, len(img)))


def cmd_mutate(a):
    img = bytearray(Path(a.infile).read_bytes())
    if a.wrong_slot:
        base = slot_base(a.wrong_slot)
        # link_base (offset 12) names the other slot; the header crc follows
        struct.pack_into("<I", img, 12, base + D["PY32_HDR_SIZE"])
        struct.pack_into("<I", img, 24, zlib.crc32(bytes(img[:24])))
    if a.bad_crc:
        img[-1] ^= 0xFF                 # payload byte: the header crc stays valid
    Path(a.out).write_bytes(bytes(img))
    print("%s: %d B" % (a.out, len(img)))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = ap.add_subparsers(dest="cmd", required=True)
    p = sp.add_parser("pack")
    p.add_argument("--version", required=True)
    p.add_argument("--build", required=True)
    p.add_argument("--boot", required=True)
    p.add_argument("--a", required=True)
    p.add_argument("--b", required=True)
    p.add_argument("--out", required=True)
    p.set_defaults(fn=cmd_pack)
    p = sp.add_parser("slot")
    p.add_argument("--version", required=True)
    p.add_argument("--build", required=True)
    p.add_argument("--slot", choices=["a", "b"], required=True)
    p.add_argument("--app", required=True)
    p.add_argument("--out", required=True)
    p.set_defaults(fn=cmd_slot)
    p = sp.add_parser("mutate")
    p.add_argument("--in", dest="infile", required=True)
    p.add_argument("--wrong-slot", choices=["a", "b"])
    p.add_argument("--bad-crc", action="store_true")
    p.add_argument("--out", required=True)
    p.set_defaults(fn=cmd_mutate)
    a = ap.parse_args()
    a.fn(a)


if __name__ == "__main__":
    main()
