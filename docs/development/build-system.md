# Build system

`setup.sh` is the entry point for applying the overlay and building the
firmware.

## Commands

```bash
# Full non-interactive image build
./setup.sh build

# Full build with module firmware built from source / reused as-is
./setup.sh build --with-mcu
./setup.sh build --no-mcu

# Apply the overlay and regenerate the OpenWrt configuration only
./setup.sh --sync

# Restore the SDK to the recorded vendor-patched base
./setup.sh --restore-base

# Regenerate the OpenWrt .config inside a lunched environment
./setup.sh --defconfig

# Alias for --restore-base
./setup.sh --unlink

# Remove build outputs and keep the overlay
./setup.sh --cleanup

# Clear local build state
./setup.sh --reset
```

`./setup.sh build` runs the complete verified path: in-tree PY32 and SAMD21
firmware builds when the host toolchains are present, SDK base restore,
overlay and strict patches, `envsetup` and `lunch`, OpenWrt defconfig
regeneration, make, module/rootfs pre-pack, image pack, and artifact/ABI
checks.

`--with-mcu` fails if `arm-none-eabi-gcc` or PlatformIO is missing.
`--no-mcu` uses `firmware-bundle/` unchanged. The default is `auto`.

For manual shell work inside the SDK, `source setup.sh` defines a `mp`
shortcut. Sourcing the script alone does not synchronize the overlay; run
`./setup.sh --sync` or `./setup.sh build` before compiling.

## Environment

The default paths are:

```text
tina-sdk/tina-v861/
build/tina-v861 -> ../tina-sdk/tina-v861
```

Override the SDK and vendor-patch locations when needed:

```bash
export REGS_SDK_DIR=/path/to/tina-sdk/tina-v861
export VENDOR_PATCH_DIR=/path/to/vendor/patches
```

Control module-firmware rebuilding with:

```bash
export REGOOGLES_REBUILD_MCU=auto   # default: build when toolchains exist
export REGOOGLES_REBUILD_MCU=1      # require a source build
export REGOOGLES_REBUILD_MCU=0      # reuse firmware-bundle/ unchanged
```

The full image is written under
`$SDK_DIR/out/v861/regoggles/openwrt/` and has the name
`v881m3-wb2_linux_regoggles_uart0.img`.

## Rules

- Do not edit the Tina SDK or generated OpenWrt `.config` by hand.
- Keep SDK modifications in `patches/` and board files in the overlay.
- Build from the recorded vendor-patched SDK base; `setup.sh` restores it
  before every overlay.
- Patches must apply strictly to the restored base with `--fuzz=0`.
- The image must be rv64 + musl lp64d; see
  [Build](/start/build-from-source#verify-the-artifact).

For SDK provenance, see [SDK overlay](/development/tina-sdk-overlay).
