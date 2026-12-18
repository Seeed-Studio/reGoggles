#!/bin/sh
# ota-env-restore.sh — full U-Boot env restore via fw_setenv (RUN ON BOARD).
#
# The cold-env bug (2026-11-04 note): after a fresh full flash, the FIRST
# libubootenv write made INSIDE the swupdate process rebuilds the whole
# env from the compiled-in defaults (bootp/nfsroot junk), wiping the
# switch_to_A/B scripts and boot args — the board then hangs at U-Boot.
# fw_setenv writes from the CLI are safe; once the env has been rewritten
# once this way, every later OTA write is a clean incremental update.
#
# Usage (bench, from the workstation):
#   adb push device/configs/regoggles/env.cfg /tmp/env.cfg
#   adb push scripts/ota-env-restore.sh /tmp/ota-env-restore.sh
#   adb shell sh /tmp/ota-env-restore.sh /tmp/env.cfg
#
# REQUIRED before the first OTA after any fresh flash.
[ -f "${1:-/tmp/env.cfg}" ] || { echo "usage: $0 env.cfg (on board)"; exit 1; }
ENVCFG="$1"

grep -v '^[[:space:]]*#' "$ENVCFG" | grep = | while IFS= read -r line; do
	k="${line%%=*}"
	v="${line#*=}"
	[ -n "$k" ] || continue
	fw_setenv "$k" "$v" || { echo "FAILED: $k"; exit 1; }
done
echo "env restored from $ENVCFG:"
fw_printenv boot_partition mmc_root altbootcmd switch_to_A 2>/dev/null | head -4
