#!/usr/bin/env bash
# firmware-bundle.sh — the firmware the image ships for the device's own chips
# (companion, MCU modules), kept in firmware-bundle/ and baked into the rootfs
# by setup.sh --pre-pack.
#
#   scripts/firmware-bundle.sh add <target> <version> <file>   target: wq | py32 | samd21
#   scripts/firmware-bundle.sh remove <target>
#   scripts/firmware-bundle.sh list
#
# One latest file per target. MANIFEST carries one line per target —
# "<target> <version> <rootfs path> <sha256>" — and lands in the image as
# /etc/regoggles/bundled-firmware; otad offers the file when the chip runs
# another version (ota.wq.status / ota.py32.status / ota.samd21.status →
# bundled, update_available). py32 and samd21 take one file with both slot
# images; the installer picks the inactive slot's image from it.
# The directory is gitignored: no firmware binaries in the tree.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DIR="$ROOT/firmware-bundle"
MAN="$DIR/MANIFEST"

image_path() { echo "usr/share/regoggles/firmware/$1.bin"; }

cmd="${1:-list}"
case "$cmd" in
add)
	target="${2:?target}"; version="${3:?version}"; file="${4:?file}"
	[ -f "$file" ] || { echo "no such file: $file" >&2; exit 1; }
	mkdir -p "$DIR"
	cp "$file" "$DIR/$target.bin"
	sha="$(sha256sum "$DIR/$target.bin" | cut -d' ' -f1)"
	line="$target $version $(image_path "$target") $sha"
	# replace that target's line, keep the others
	[ -f "$MAN" ] && grep -v "^$target " "$MAN" > "$MAN.tmp" || : > "$MAN.tmp"
	echo "$line" >> "$MAN.tmp"
	mv "$MAN.tmp" "$MAN"
	echo "$line"
	;;
remove)
	target="${2:?target}"
	[ -f "$MAN" ] && { grep -v "^$target " "$MAN" > "$MAN.tmp" || true; mv "$MAN.tmp" "$MAN"; }
	rm -f "$DIR/$target.bin"
	;;
list)
	[ -f "$MAN" ] && cat "$MAN" || echo "(no bundled firmware)"
	;;
*)
	sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//'
	exit 1
	;;
esac
