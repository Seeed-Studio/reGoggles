# Build

A complete build starts with a clean Tina V861 SDK, applies the pinned vendor
patches and this repository's overlay, and ends with one flashable image. The
SDK and vendor patch bundles are external inputs and are not redistributed
here.

<Diagram
  src="/diagrams/overlay-build.svg"
  alt="Build model diagram showing a clean pinned Tina SDK plus vendor patches and the reGoggles overlay producing the rv64 firmware image"
  caption="The repository contains the full reGoggles overlay. The pinned SDK and vendor patches are applied before the overlay to produce the image."
/>

## Requirements

- A Linux host environment supported by the Tina V861 SDK.
- A repo-managed Tina V861 SDK checkout matching the release and manifest in
  `sdk-version.txt`:
  - release: `ipc-v861-tina-v1.1-release`
  - branch: `product-ipc-v861-tina-stable`
  - manifest commit: `4d10fa0fd87d15df9f7a5bea0152c63e062c6004`
- The vendor patch bundles referenced by `sdk-version.txt`.
- The host tools expected by the Tina SDK build, including Git, `make`, Python
  3, `rsync`, and standard archive tools.
- Optional host toolchains for the in-tree module firmware:
  - `arm-none-eabi-gcc` for the PY32 camera-module bridge;
  - PlatformIO (`pio` or `platformio`) for the SAMD21 I/O expansion module.

When both toolchains are available, `./setup.sh build` compiles the PY32 and
SAMD21 firmware from `mcu/` and updates `firmware-bundle/` before packing the
image. When they are unavailable, the existing files in `firmware-bundle/` are
used unchanged.

## Getting the SDK

The Tina V861 SDK is Allwinner vendor software and is not redistributed in
this repository. The overlay is pinned to the release and manifest recorded
in `sdk-version.txt`.

::: info Allwinner SDK availability
Allwinner is preparing the public **Tina V861 SDK** release for **2027 Q1**.
The download location and checksums for the release matching
`sdk-version.txt` will be published here when it becomes available.

Until then, obtain an SDK checkout from Allwinner through an evaluation kit or
partner agreement. It must match the release and manifest commit in
`sdk-version.txt`; the vendor patch bundles listed there are also required.
:::

When you have the SDK, confirm the manifest pin before building:

```bash
git -C tina-sdk/tina-v861/.repo/manifests rev-parse HEAD
# must match SDK_MANIFEST_COMMIT in sdk-version.txt
```

If the manifest commit differs, the build stops at the pin check. Use the
matching SDK release, or update `sdk-version.txt` together with a new base
snapshot (see [SDK overlay](/development/tina-sdk-overlay)).

## SDK setup

Place the vendor SDK checkout at `tina-sdk/tina-v861` and create the local
symlink used by `setup.sh`:

```bash
mkdir -p tina-sdk build
ln -s ../tina-sdk/tina-v861 build/tina-v861
```

Place the vendor patch bundles in `tina-sdk/patches/`. Keep the SDK checkout
unmodified; repository-specific changes belong in `patches/` or in the
overlay directories.

If the SDK is stored elsewhere, use the environment overrides instead:

```bash
export REGS_SDK_DIR=/path/to/tina-sdk/tina-v861
export VENDOR_PATCH_DIR=/path/to/vendor/patches
```

## Vendor patches

The vendor patch sets must be applied before the overlay patches are applied.

```bash
scripts/sdk-vendor-patches.sh --apply
scripts/sdk-vendor-patches.sh --check
```

The script verifies the manifest pin and applies the vendor patch sets
recorded in `sdk-version.txt`. A clean checkout should report the expected
release, SPL, and build-fix state after the check.

The first `setup.sh` run records the vendor-patched HEAD of every SDK project
in `.regoggles-sdk-base.json` and restores the worktrees to that base. Later
runs restore the same base before overlaying, so overlay edits and patches
never accumulate in the SDK. To recreate the snapshot by hand after a clean
vendor-patch apply:

```bash
python3 scripts/sdk_base.py snapshot
python3 scripts/sdk_base.py verify --clean
```

On an existing overlay checkout whose HEADs are still the vendor-patched
commits, use `snapshot --from-heads` followed by `restore`.

## Build

From the repository root:

```bash
./setup.sh build
```

The command performs the following steps:

1. Builds the in-tree PY32 and SAMD21 firmware when the host toolchains are
   present, and updates `firmware-bundle/` and its `MANIFEST`. The WQ
   companion image is an external binary and is left untouched.
2. Restores the SDK to the recorded vendor-patched base.
3. Overlays board, BSP, OpenWrt, SPL, RTOS, and platform files onto the SDK.
4. Regenerates the RTOS project configuration and applies the text patches
   under `patches/` strictly, in filename order.
5. Regenerates the OpenWrt configuration and runs the `v861-regoggles-tina`
   lunch target and full build.
6. Adds kernel modules and `firmware-bundle` files to the root filesystem.
7. Packs the image and checks the artifact name and architecture.

Control the module-firmware step with:

```bash
./setup.sh build --with-mcu   # require PY32 + SAMD21 builds
./setup.sh build --no-mcu     # pack the existing firmware-bundle unchanged
```

The default is `auto`: build from source when the host toolchains are present,
otherwise reuse `firmware-bundle/`.

The generated image is:

```text
build/tina-v861/out/v861/regoggles/openwrt/v881m3-wb2_linux_regoggles_uart0.img
```

When `REGS_SDK_DIR` is set, the output directory is
`$REGS_SDK_DIR/out/v861/regoggles/openwrt/`.

## Verify

```bash
SDK_DIR="${REGS_SDK_DIR:-$PWD/build/tina-v861}"
grep 'LICHEE_ARCH' "$SDK_DIR/out/v861/regoggles/openwrt/.buildconfig"
readelf -h "$(find "$SDK_DIR/out/v861/regoggles" -type f -name vmlinux -print -quit)" | grep -E 'Class:|Machine:'
readelf -h "$(find "$SDK_DIR/out/v861/regoggles" -type f -name busybox -print -quit)" | grep -E 'Class:|Machine:'
readelf -l "$(find "$SDK_DIR/out/v861/regoggles" -type f -name busybox -print -quit)" | grep -i interpreter
```

The checks must report:

- `LICHEE_ARCH=riscv64`
- `ELF64` and `RISC-V` for both `vmlinux` and `busybox`
- `/lib/ld-musl-riscv64.so.1` as the busybox interpreter

The scope label in `LICHEE_ROOTFS` can contain a glibc-looking name even when
the root filesystem uses musl. Use the busybox interpreter check as the
authoritative libc check.

## Problems

- **A patch does not apply cleanly.** The SDK is not at the recorded vendor
  base. Run `./setup.sh --restore-base` or regenerate the snapshot with
  `python3 scripts/sdk_base.py snapshot --from-heads`, then retry.
- **The SDK base snapshot was captured for a different manifest.** Update
  `sdk-version.txt`, apply the vendor patch sets, and take a new snapshot.
- **The SDK is not found.** Check `build/tina-v861` or set `REGS_SDK_DIR`.
- **The artifact is named `v861_...` or `evt...`.** The lunch target was not
  selected correctly; rerun `./setup.sh build` from the repository root.

For the overlay model and script details, see
[SDK overlay](/development/tina-sdk-overlay) and
[Build system](/development/build-system).
