#!/usr/bin/env bash
# build-swu.sh — assemble the SWUpdate A/B bundle (.swu) from pack output.
#
#   scripts/build-swu.sh [out.swu]     # default: firmware-archive/<date>-ab.swu
#
# Mirrors sw-subimgs-ab.cfg: boot0_sdcard.fex:boot0, boot_package.fex:uboot,
# boot.fex:kernel, rootfs.fex:rootfs, amp_rv0.fex:riscv, plus
# sw-description-ab with the @<name> sha256/size placeholders resolved
# (per-attribute: sha256 gets the hex digest, size the byte count).
# .swu layout: sw-description followed by a newc cpio of the payloads.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUTDIR="$ROOT/build/tina-v861/out/v861/regoggles"
PACK="$OUTDIR/pack_out"
SWDESC="$ROOT/openwrt/target/v861/v861-regoggles/swupdate/sw-description-ab"
DEST="${1:-$ROOT/firmware-archive/$(date +%F)-ab.swu}"
case "$DEST" in /*) ;; *) DEST="$PWD/$DEST" ;; esac    # written from inside $STAGE

declare -A SRC=( [boot0]=boot0_sdcard.fex [uboot]=boot_package.fex
                 [kernel]=boot.fex [rootfs]=rootfs.fex [riscv]=amp_rv0.fex )

for f in "${SRC[@]}"; do
	[ -f "$PACK/$f" ] || { echo "missing pack artifact: $PACK/$f (run ./setup.sh build)" >&2; exit 1; }
done

STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT
cp "$SWDESC" "$STAGE/sw-description"

ARGS=()
for name in "${!SRC[@]}"; do
	cp "$PACK/${SRC[$name]}" "$STAGE/$name"
	sha=$(sha256sum "$STAGE/$name" | cut -d' ' -f1)
	size=$(stat -c %s "$STAGE/$name")
	ARGS+=( -e "s|sha256 = \"@$name\"|sha256 = \"$sha\"|g"
	        -e "s|size = \"@$name\"|size = \"$size\"|g" )
	echo "  $name  ${SRC[$name]}  $size bytes  sha256 ${sha:0:12}…"
done
sed -i "${ARGS[@]}" "$STAGE/sw-description"
grep -q '@' "$STAGE/sw-description" && { echo "unresolved @placeholder remains" >&2; exit 1; }

# Vendor packing law (build/buildbase.sh pack_swr): the .swu IS a cpio
# -H crc archive whose first entry is sw-description itself (from the
# first swota_file_list mapping), followed by the payloads and an md5
# manifest; no external concatenation, no alignment games.
cp "$STAGE/sw-description" "$STAGE/sw-description.bk"
( cd "$STAGE"
  : > cpio_item_md5
  for name in sw-description boot0 uboot kernel rootfs riscv; do
	md5sum "$name" >> cpio_item_md5
  done
  printf '%s\n' sw-description boot0 uboot kernel rootfs riscv cpio_item_md5 \
	| cpio -o -H crc --quiet > "$DEST" )
diff "$STAGE/sw-description.bk" "$STAGE/sw-description" >/dev/null || true
echo "swu: $DEST ($(stat -c %s "$DEST") bytes)"
