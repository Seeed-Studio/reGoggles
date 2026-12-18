#!/usr/bin/env python3
"""samd21_ota.py — flash the MODULE2 SAMD21 over I2C (SPEC §6.3).

Runs ON the V881 (uses i2ctransfer over /dev/i2c-1). Flow:

    app (0x21/0x22/0x23) --0x53=0xB0--> bootloader (0x10) serves OTA at 0x21
    write target/size/expected-CRC -> BEGIN -> stream pages -> FINALIZE
    ACTIVATE -> slot flips -> reboot -> new image runs

Usage: samd21_ota.py <firmware.bin> [slot 0|1]

The image is streamed one 256-byte erase row at a time; after each row the
tool waits for RG_REG_OTA_OFFSET to advance, because the bootloader does the
flash write from its main loop (never from the I2C interrupt).
"""
import subprocess
import sys
import time

BUS = 1
ADDR = 0x21
# Wire's receive ring buffer is 256 B and the register pointer costs one
# byte, so a transaction carries at most 255 payload bytes. 128 keeps
# headroom and still fills one 256 B erase row every two chunks.
CHUNK = 128
ROW = 256

REG_ID, REG_VERSION = 0x00, 0x01
REG_FW_STATE = 0x06
REG_OTA_STATE, REG_OTA_TARGET, REG_OTA_ERR = 0x40, 0x41, 0x43
REG_OTA_OFFSET, REG_OTA_SIZE = 0x44, 0x48
REG_OTA_CMD, REG_OTA_DATA = 0x50, 0x51
REG_OTA_CRC_EXPECT = 0x54
REG_REBOOT_CMD = 0x53

CMD_BEGIN, CMD_FINALIZE, CMD_ACTIVATE = 0x01, 0x02, 0x04
REBOOT_STAY_BOOT = 0xB0


def _xfer(msgs):
    cmd = ["i2ctransfer", "-f", "-y", str(BUS)] + msgs
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError("i2ctransfer failed: %s" % (r.stderr.strip() or r.stdout.strip()))
    return r.stdout.strip()


def read(reg, n=1):
    _xfer(["w1@0x%02x" % ADDR, "0x%02x" % reg])
    out = _xfer(["r%d@0x%02x" % (n, ADDR)])
    vals = [int(t, 16) for t in out.replace(",", " ").split()]
    if len(vals) != n:
        raise RuntimeError("short read: %r" % out)
    return bytes(vals)


def write(reg, data):
    msgs = ["w%d@0x%02x" % (1 + len(data), ADDR), "0x%02x" % reg]
    msgs += ["0x%02x" % b for b in data]
    _xfer(msgs)


def read_u32(reg):
    return int.from_bytes(read(reg, 4), "little")


def write_u32(reg, value):
    write(reg, value.to_bytes(4, "little"))


def crc32(data):
    crc = 0xFFFFFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0xEDB88320 & -(crc & 1))
    return crc ^ 0xFFFFFFFF


def wait_version(want, timeout=10.0):
    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        try:
            last = read(REG_VERSION)[0]
            if last == want:
                return last
        except RuntimeError:
            pass
        time.sleep(0.2)
    raise RuntimeError("version %r never became 0x%02x" % (last, want))


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 1

    image = open(sys.argv[1], "rb").read()
    slot = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    digest = crc32(image)
    print("image %d bytes, crc32 %08x, target slot %d" % (len(image), digest, slot))

    # 1. Ask the application to hand over to the bootloader.
    ver = read(REG_VERSION)[0]
    print("current VERSION = 0x%02x" % ver)
    if ver != 0x10:
        write(REG_REBOOT_CMD, bytes([REBOOT_STAY_BOOT]))
        wait_version(0x10)
        print("bootloader is serving OTA")

    # 2. Session setup.
    write(REG_OTA_TARGET, bytes([slot]))
    write(REG_OTA_CMD, bytes([CMD_BEGIN]))
    write_u32(REG_OTA_SIZE, len(image))
    write_u32(REG_OTA_CRC_EXPECT, digest)

    # 3. Stream the image. After every completed 256 B row, wait for the
    #    bootloader to erase+write it before pushing more.
    sent = 0
    while sent < len(image):
        chunk = image[sent:sent + CHUNK]
        write(REG_OTA_DATA, chunk)
        sent += len(chunk)

        if sent % ROW == 0:
            deadline = time.time() + 3.0
            while read_u32(REG_OTA_OFFSET) < sent:
                if time.time() > deadline:
                    raise RuntimeError("offset stalled at %d" % sent)
                time.sleep(0.002)
        if sent % (ROW * 8) == 0:
            print("  %d/%d" % (sent, len(image)))

    # 4. Verify and activate.
    write(REG_OTA_CMD, bytes([CMD_FINALIZE]))
    state = read(REG_OTA_STATE)[0]
    err = read(REG_OTA_ERR)[0]
    if state != 0x04 or err != 0:
        raise RuntimeError("FINALIZE failed: state=0x%02x err=0x%02x" % (state, err))
    print("FINALIZE ok (state=DONE, err=0)")

    write(REG_OTA_CMD, bytes([CMD_ACTIVATE]))
    print("ACTIVATE sent, waiting for the new image...")

    ver = wait_version(0x23, timeout=15.0)
    fw = read(REG_FW_STATE)[0]
    print("new image running: VERSION=0x%02x FW_STATE=0x%02x" % (ver, fw))
    active_b = bool(fw & 0x04)
    if active_b != bool(slot):
        print("WARNING: active slot does not match the installed target %d" % slot)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as exc:  # noqa: BLE001 - CLI tool
        print("OTA FAILED: %s" % exc)
        sys.exit(1)