#!/bin/sh
# samd21_ota_cut.sh <sleep_s> <image> — TIMED power-cut trigger (runs ON the
# V881, keep it on /mnt/UDISK: /tmp is wiped on every power cut).
#
# Measured facts this design is built on: the WQ's wq_reset takes ~4.5 s
# from the sysfs write until the rail actually drops, and a daemon install
# runs ~4.2 s end to end. A cut triggered after WATCHING progress can never
# land in flight — it always arrives after the install finished. So this
# fires the reset FIRST and starts the install sleep_s seconds later: the
# rail then drops ~(4.5 - sleep_s) s into the install.
#   sleep 4 -> handover (~0.3 s in)    3 -> early stream (~25%)
#   2 -> mid stream (~55%)             1 -> late stream (~80%)
#   0 -> finalize/ACTIVATE boundary
# The marker (armed time) lands on UDISK for the host. Exit 4 = the rail
# never dropped; any in-flight cut kills the board (and this script) before
# it returns.
MARK=/mnt/UDISK/ota-cut-fired.txt
WQR=/sys/bus/serial/drivers/wq7036/serial0-0/wq_reset
SLEEP=${1:-}
IMG=${2:-}
[ -n "$SLEEP" ] && [ -n "$IMG" ] || { echo "usage: samd21_ota_cut.sh <sleep_s> <image>"; exit 1; }
[ -w "$WQR" ] || { echo "no $WQR (WQ driver without reset sysfs)"; exit 1; }

echo "cut armed sleep=$SLEEP img=$IMG at $(date +%s)" > "$MARK"
sync
( echo 1 > "$WQR" ) 2>/dev/null &
sleep "$SLEEP"
ubus call regoggles.ota ota.samd21.install "{\"path\":\"$IMG\"}" >/dev/null 2>&1
# Still here ~6 s later means the rail never dropped.
sleep 6
echo "RAIL DID NOT DROP — wq_reset had no effect"
exit 4
