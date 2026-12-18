#!/usr/bin/env bash
# Build the in-tree MCU firmware and update firmware-bundle/.
#
#   PY32 camera-module bridge: arm-none-eabi-gcc + Make
#   SAMD21 I/O expansion bridge: PlatformIO app + app_b + boot_prod
#
# The WQ companion-chip image is not built here: its source is outside this
# repository. An existing firmware-bundle/wq.bin is left untouched.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PY32_DIR="$ROOT/mcu/py32-i2c-proxy"
SAMD_DIR="$ROOT/mcu/samd21-bridge"

die() { echo "ERROR: $*" >&2; exit 1; }

command -v make >/dev/null 2>&1 || die "make is required"
command -v python3 >/dev/null 2>&1 || die "python3 is required"
command -v arm-none-eabi-gcc >/dev/null 2>&1 \
    || die "arm-none-eabi-gcc is required for the PY32 firmware"
PIO_BIN="${PIO_BIN:-$(command -v pio || command -v platformio || true)}"
[ -n "$PIO_BIN" ] || die "PlatformIO (pio) is required for the SAMD21 firmware"

samd_build_id() {
    awk -v env="$1" '
        $0 == "[env:" env "]" { on = 1; next }
        /^\[/ { on = 0 }
        on && /RG_BUILD_ID=/ {
            sub(/.*RG_BUILD_ID=/, "")
            sub(/[^0-9A-Fa-fx].*/, "")
            print
            exit
        }
    ' "$SAMD_DIR/platformio.ini"
}

PY32_VERSION="${PY32_FW_VERSION:-$(sed -n 's/^FW_VERSION ?= //p' "$PY32_DIR/Makefile" | head -1)}"
PY32_VERSION="${PY32_VERSION:-0x53}"
PY32_HEX="$(printf '%02x' "$((PY32_VERSION))")"

SAMD_BUILD="$(samd_build_id app)"
SAMD_B_BUILD="$(samd_build_id app_b)"
SAMD_BOOT_BUILD="$(samd_build_id boot_prod)"
[ -n "$SAMD_BUILD" ] || die "cannot read RG_BUILD_ID for env:app from $SAMD_DIR/platformio.ini"
[ "$SAMD_BUILD" = "$SAMD_B_BUILD" ] \
    || die "env:app and env:app_b RG_BUILD_ID differ ($SAMD_BUILD != $SAMD_B_BUILD)"
[ -n "$SAMD_BOOT_BUILD" ] || die "cannot read RG_BUILD_ID for env:boot_prod"
SAMD_VERSION="${SAMD_BUILD#0x}"
SAMD_BOOT_VERSION="${SAMD_BOOT_BUILD#0x}"

echo "[py32] building $PY32_VERSION"
# The PY32 build id is compiled into the image; rebuild cleanly so an
# incremental .o tree never keeps a stale PY32_BUILD_ID from an older HEAD.
make -C "$PY32_DIR" clean
make -C "$PY32_DIR" images FW_VERSION="$PY32_VERSION"
PY32_IMAGE="$PY32_DIR/build/py32-fw-${PY32_HEX}-dual.bin"
[ -f "$PY32_IMAGE" ] || die "PY32 image was not produced: $PY32_IMAGE"

echo "[samd21] building $SAMD_BUILD"
"$PIO_BIN" run -d "$SAMD_DIR" -e app
"$PIO_BIN" run -d "$SAMD_DIR" -e app_b
"$PIO_BIN" run -d "$SAMD_DIR" -e boot_prod

SAMD_APP_A="$SAMD_DIR/.pio/build/app/firmware.bin"
SAMD_APP_B="$SAMD_DIR/.pio/build/app_b/firmware.bin"
SAMD_BOOT="$SAMD_DIR/.pio/build/boot_prod/firmware.bin"
for f in "$SAMD_APP_A" "$SAMD_APP_B" "$SAMD_BOOT"; do
    [ -f "$f" ] || die "PlatformIO did not produce $f"
done

mkdir -p "$SAMD_DIR/build"
SAMD_IMAGE="$SAMD_DIR/build/samd21-fw-${SAMD_VERSION}-dual.bin"
python3 "$SAMD_DIR/tools/mkfw.py" \
    --build "$SAMD_BUILD" \
    --a "$SAMD_APP_A" \
    --b "$SAMD_APP_B" \
    --out "$SAMD_IMAGE"
[ -f "$SAMD_IMAGE" ] || die "SAMD21 image was not produced: $SAMD_IMAGE"

SAMD_BOOT_IMAGE="$SAMD_DIR/build/samd21-boot-${SAMD_BOOT_VERSION}-prod.bin"
cp -f "$SAMD_BOOT" "$SAMD_BOOT_IMAGE"
echo "[samd21] production bootloader: $SAMD_BOOT_IMAGE (SWD first flash, not OTA)"

echo "[bundle] updating PY32 and SAMD21"
"$ROOT/scripts/firmware-bundle.sh" add py32 "$PY32_VERSION" "$PY32_IMAGE"
"$ROOT/scripts/firmware-bundle.sh" add samd21 "$SAMD_VERSION" "$SAMD_IMAGE"

if [ -f "$ROOT/firmware-bundle/wq.bin" ]; then
    echo "[wq] keeping existing firmware-bundle/wq.bin (external companion build)"
else
    echo "[wq] no prebuilt firmware-bundle/wq.bin present"
fi

echo "[bundle] current manifest"
"$ROOT/scripts/firmware-bundle.sh" list
