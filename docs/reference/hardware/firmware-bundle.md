# Bundle

`firmware-bundle/` contains the module firmware shipped with the complete
image. It covers the WQ companion chip, the PY32 camera-module bridge, and
the SAMD21 I/O expansion module.

## Sources

The PY32 and SAMD21 firmware sources live in this repository:

- `mcu/py32-i2c-proxy/` builds with `arm-none-eabi-gcc` and `make`;
- `mcu/samd21-bridge/` builds with PlatformIO.

`scripts/build-mcu-firmware.sh` compiles both, packs the dual-slot images, and
updates `firmware-bundle/` and its `MANIFEST`. `./setup.sh build` runs this
step when both host toolchains are available; pass `--no-mcu` to reuse the
existing bundle unchanged.

The SAMD21 production bootloader (`env:boot_prod`) is also built from source
for SWD first-flash images. It is not part of the OTA bundle: the SAMD21
bundle entry carries the slot A and slot B application images.

The WQ companion firmware is built from an external source tree. Its binary
is supplied in `firmware-bundle/wq.bin` and is not rebuilt by
`scripts/build-mcu-firmware.sh`.

## Manifest

`firmware-bundle/MANIFEST` has one line per target:

```text
<target> <version> <rootfs-path> <sha256>
```

The filename in the third field identifies the binary in the bundle. During
the image build, `setup.sh` verifies every file against the SHA-256 entry and
adds the valid files to the root filesystem for device update and OTA use. A
missing file or checksum mismatch stops the build.

At runtime, the corresponding `ota.*` status method reports the bundled
version and whether the running module is up to date. `sys.versions` performs
the same comparison as part of its consistency check.

## Terms

The files in the bundle are vendor-provided firmware. Redistribution and use
are governed by the vendor's terms; confirm those terms before publishing the
repository or release images. See
[Notices](/reference/third-party-notices).

See [Build](/start/build-from-source) and [Updates](/guides/ota-and-recovery).
