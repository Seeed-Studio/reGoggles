# py32-i2c-proxy — camera-2 I2C bridge (PY32F031K28U7)

The MCU on the camera-2 module forwards the V881's I2C to the sensor and
carries a bootloader that upgrades itself over that same I2C. The protocol,
the flash layout and the image format are specified in [SPEC.md](SPEC.md); the
numbers live once in `src/py32_proto.h`.

## Build

    make                 # bootloader + slot A + slot B applications + images
    make tests           # test images under build/tests/ (another version, dies at
                         # boot, dies at 11 s, wrong slot, bad CRC)
    make FW_VERSION=0x51 images   # another version of the normal images

`arm-none-eabi-gcc` 13.2 or later on the PATH.
Output under `build/`:

| file | use |
|---|---|
| `py32-fw-<ver>-dual.bin` | what the image ships and `ota.py32.install` takes (both slots) |
| `py32-fw-<ver>-a.img`, `-b.img` | one slot image each (the shell helper `tools/bench/py32-ota.sh`) |
| `py32-fw-<ver>-prod.bin` | the SWD first flash at `0x08000000` (bootloader + slot A + first metadata record) |

`make images` also refreshes the single in-tree snapshot `prebuilt/py32-i2c-proxy-v<ver>-prod.bin`.

## Ship it in the main image

    scripts/firmware-bundle.sh add py32 0x53 build/py32-fw-53-dual.bin

The main image then carries the file, and otad offers it when the module runs
another version or build (`ota.py32.status → update_available`, console button).

## First flash (needed once per module: fw 0x4C has no bootloader)

pyOCD with the committed Puya pack, SWD on PA13/PA14. pyOCD drives a J-Link
probe directly; from the bench the probe sits on the jump host and is attached
over usbip (see `docs/development/testing.md`).

    make flash-prod        # = pyocd flash --pack vendor/Puya.PY32F0xx_DFP.1.2.6.pack -t py32f031x8 \
                           #   --base-address 0x08000000 build/py32-fw-<ver>-prod.bin

Back the chip up first (`pyocd cmd … -c "savemem 0x08000000 65536 backup.bin"`).
After the flash pyOCD leaves the debugger attached, so the module does not arm
its watchdog until the next reset without it — power-cycle the slot or send a
plain reset before handing the module on.

Verify from the V881 (`i2ctransfer -f -y 1 w1@0x11 <reg> r1@0x11`): `0x00` →
`0x11`, `0x01` → the application version, `0x06` → slot A valid, active A, not
in the bootloader; or `cat /sys/bus/i2c/devices/1-0011/fw_state`.

## Upgrades in the field

`ubus call regoggles.ota ota.py32.install {"path": "<dual image>"}` —
documented in `docs/api/objects/ota.md`; the bench check is
`tools/bench/py32-ota-check.sh` (round trip, cancel, die-at-boot, die-at-11 s,
power cuts during the upgrade, host reboot mid-install).

## Measure

`tools/flash_measure/` (`make -C tools/flash_measure`) is the one-off program
that measured the flash controller on chip (page program 1.1 ms, page and
sector erase 3.9 ms, the core stalls throughout). Flash it only for a new
silicon revision.
