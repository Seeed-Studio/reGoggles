#!/bin/sh
# py32-ota-check.sh — upgrade and failure injection for the PY32 camera-2
# bridge, through otad and the bridge driver's sysfs. Runs on the V881.
#
#   py32-ota-check.sh [rounds-erase] [rounds-activate] [rounds-trial]
#
# Stage first (from mcu/py32-i2c-proxy after `make && make tests`), all in
# $DIR (default /tmp/py32ota): py32-fw-<ver>-dual.bin (normal), and for the
# other version the a and b variants of fw, hangboot (dies before serving),
# hang11 (dies at 11 s) and badcrc — the failure images are picked per run
# for the slot that is inactive at that moment. Every cut is the companion switching slot 1
# off — the module really loses power mid-flash. Default 10/10/3 rounds.
# PASS/FAIL lines; exit 1 when any check failed. The last section reboots the
# glasses in the middle of an install: look at the status after it is back.
DIR=${DIR:-/tmp/py32ota}
SYS=/sys/bus/i2c/devices/1-0011
pass=0; fail=0
ck() { if [ "$1" = 0 ]; then pass=$((pass + 1)); echo "PASS: $2"; else fail=$((fail + 1)); echo "FAIL: $2${3:+ — $3}"; fi; }
# whitespace stripped: ubus prints "key": value, the patterns below have none
ub() { ubus call regoggles.ota "$1" "$2" 2>&1 | tr -d '\n\t '; }
ins() { ub ota.py32.install "{\"path\":\"$1\"}"; }
st() { ub ota.py32.status '{}'; }
fw() { cat $SYS/fw_state 2>/dev/null; }
fwget() { fw | tr ' ' '\n' | sed -n "s/^$1=//p" | head -1; }
# wait until otad is no longer installing (N half-second polls)
wend() { local n=$1 k=0; while [ $k -lt $n ]; do case "$(st)" in *'"install":{"state":"installing"'*) usleep 500000; k=$((k + 1)) ;; *) break ;; esac; done; }
# the single-slot test image for the slot that is inactive right now
pick() { local l=a; [ "$(fwget active)" = A ] && l=b; ls $DIR/$1-??-$l.img 2>/dev/null | head -1; }
field() { echo "$1" | sed -n "s/.*\"$2\":\"\([^\"]*\)\".*/\1/p"; }
# wait for idle, install, wait for the end; prints the status JSON
run() { wend 120; r=$(ins "$1"); case "$r" in *'"accepted":true'*) ;; *) echo "  (not accepted: $r)"; esac; wend 120; st; }
res() { case "$1" in *'"state":"done"'*) ck 0 "done: $(field "$1" stage)";; *) ck 1 "done" "$(field "$1" error)";; esac; }
slot_of() { fwget active; }

D=$(ls $DIR/py32-fw-*-dual.bin 2>/dev/null | head -1)
A=$(ls $DIR/fw??-a.img 2>/dev/null | head -1); B=$(ls $DIR/fw??-b.img 2>/dev/null | head -1)
[ -n "$D" ] && [ -n "$A" ] && [ -n "$B" ] || { echo "stage the images in $DIR first (see the header)"; exit 2; }

echo "== 0. the bridge on the bundled firmware (so that the version checks below have a reference) =="
wend 120
case "$(st)" in *'"update_available":true'*)
	bp=$(st | sed -n 's/.*"bundled":{"version":"[^"]*","build":"[^"]*","path":"\([^"]*\)".*/\1/p')
	r=$(run "$bp"); res "$r" ;;
*) echo "  (already on the bundled firmware, or the image ships none)" ;;
esac

echo "== 1. status =="
wend 120
s=$(st); ck $([ "$(fwget boot)" = 0 ] && [ -n "$(fwget version)" ] && echo 0 || echo 1) "bridge present and answering ($(fw))" "$s"
v0=$(fwget version); s0=$(slot_of)
[ "$(fwget trial)" = 0 ]; ck $? "application running ($v0, slot $s0), not on trial" "$(fw)"
[ "$(fwget a_valid)" = 1 ] || [ "$(fwget b_valid)" = 1 ]; ck $? "at least one slot holds a valid image" "$(fw)"
c0=$(cat $SYS/chip_id 2>/dev/null)
if [ "$v0" \> "0x52" ]; then
	[ "${#c0}" = 24 ]; ck $? "chip ID read ($c0)"
	case "$s" in *'"chip_id":"'$c0'"'*) ck 0 "ota.py32.status carries the chip_id";; *) ck 1 "ota.py32.status carries the chip_id" "$s";; esac
else
	[ -z "$c0" ]; ck $? "no chip ID before firmware 0x53 (reads '$c0')"
fi
case "$s" in *'"bootloader":true'*) ck 0 "has a bootloader (upgradeable)";; *) ck 1 "has a bootloader" "$s";; esac

echo "== 2. round trip with the normal image (inactive slot) =="
r=$(run "$D"); res "$r"
[ "$(slot_of)" != "$s0" ]; ck $? "running the other slot now ($(slot_of))"
[ "$(fwget trial)" = 0 ]; ck $? "confirmed by itself after 10 s" "$(fw)"
[ "$(fwget version)" = "$v0" ]; ck $? "same version as before ($v0)"
[ "$(cat $SYS/chip_id 2>/dev/null)" = "$c0" ]; ck $? "same chip ID after the upgrade ($c0)"

echo "== 3. a corrupt image never reaches the module =="
s1=$(slot_of); BC=$(pick badcrc)
r=$(run "$BC")
case "$(field "$r" error)" in *corrupt*) ck 0 "rejected: $(field "$r" error)";; *) ck 1 "bad CRC rejected" "$r";; esac
[ "$(fwget version)" = "$v0" ] && [ "$(fwget boot)" = 0 ] && [ "$(slot_of)" = "$s1" ]; ck $? "running image untouched" "$(fw)"

echo "== 4. the other version, then the bundled one back (update prompt) =="
[ "$(slot_of)" = A ] && IMG=$B || IMG=$A      # the image for the inactive slot
r=$(run "$IMG"); res "$r"
v1=$(fwget version)
[ "$v1" != "$v0" ]; ck $? "another version is running ($v1) in slot $(slot_of)"
case "$(st)" in *'"update_available":true'*) ck 0 "bundled firmware differs: update_available";; *) ck 1 "update_available for another version" "$(st)";; esac
bp=$(st | sed -n 's/.*"bundled":{"version":"[^"]*","build":"[^"]*","path":"\([^"]*\)".*/\1/p')
r=$(run "$bp"); res "$r"
[ "$(fwget version)" = "$v0" ]; ck $? "one click on the bundled image is back on $v0"
case "$(st)" in *'"update_available":false'*) ck 0 "no update offered once it matches";; *) ck 1 "update_available cleared" "$(st)";; esac
v0=$(fwget version); s0=$(slot_of)

echo "== 5. cancel in the middle of the write =="
wend 120; ins "$D" >/dev/null; usleep 400000
id=$(st | sed -n 's/.*"install":{"state":"installing","install_id":\([0-9]*\).*/\1/p')
ub ota.cancel "{\"install_id\":$id}" >/dev/null; wend 60; r=$(st)
case "$(field "$r" error)" in *cancel*) ck 0 "cancelled: $(field "$r" error)";; *) ck 1 "cancelled" "$r";; esac
usleep 800000; [ "$(fwget boot)" = 0 ]; ck $? "back in the application" "$(fw)"

echo "== 6. an image that dies before serving is rolled back by the module =="
s0=$(slot_of); HB=$(pick hangboot)
[ -n "$HB" ]; ck $? "hangboot image for the inactive slot is staged" "$HB"
r=$(run "$HB")
case "$(field "$r" error)" in *rolled*) ck 0 "reported: $(field "$r" error)";; *) ck 1 "rolled back" "$r";; esac
[ "$(slot_of)" = "$s0" ] && [ "$(fwget version)" = "$v0" ]; ck $? "original slot and version again" "$(fw)"
usleep 11000000; [ "$(fwget trial)" = 0 ]; ck $? "re-confirmed after the rollback" "$(fw)"

echo "== 7. an image that dies at 11 s (after confirming) is rolled back too =="
H11=$(pick hang11)
[ -n "$H11" ]; ck $? "hang11 image for the inactive slot is staged" "$H11"
r=$(run "$H11"); res "$r"
usleep 45000000
[ "$(fwget version)" = "$v0" ] && [ "$(slot_of)" = "$s0" ]; ck $? "rolled back to $v0 slot $s0 after repeated watchdog resets" "$(fw)"
usleep 11000000; [ "$(fwget trial)" = 0 ]; ck $? "confirmed again after the rollback" "$(fw)"

echo "== 8. power cuts during the upgrade (companion switches slot 1 off) =="
soak() {
	local lo=$1 hi=$2 rounds=$3 n=0 ok=0 ab=0 dead=0 real=0 tries=0
	local act IMG S
	while [ $n -lt $rounds ]; do
		wend 120
		act=$(fwget active)
		case "$act" in A) IMG=$B ;; B) IMG=$A ;; *) usleep 1500000; tries=$((tries + 1)); [ $tries -gt 5 ] && { dead=$((dead + 1)); break; }; continue ;; esac
		tries=0
		ins "$IMG" >/dev/null 2>&1 &
		usleep $(( (RANDOM % (hi - lo + 1) + lo) * 1000 ))
		case "$(st)" in *'"state":"installing"'*) real=$((real + 1)) ;; esac
		ubus call regoggles.system sys.module.power '{"slot":1,"action":"off"}' >/dev/null
		usleep 900000
		ubus call regoggles.system sys.module.power '{"slot":1,"action":"auto"}' >/dev/null
		usleep 1200000
		wend 120
		S=$(fw 2>&1)
		case "$S" in
			*"boot=0"*) ok=$((ok + 1)) ;;
			*"boot=1"*) ab=$((ab + 1)); echo abort > $SYS/ctl; usleep 800000 ;;
			*) dead=$((dead + 1)); echo "  $S" ;;
		esac
		n=$((n + 1))
	done
	echo "  cuts at ${lo}-${hi} ms: $n rounds, install underway at the cut in $real; app $ok, bootloader idle $ab, dead $dead"
	[ $dead = 0 ] && [ $ok = $n ]; ck $? "power cuts at ${lo}-${hi} ms: every round came back to the application"
	# a cut inside the erase leaves the inactive slot invalid by design; the
	# next complete install writes it again
	[ "$(fwget a_valid)" = 1 ] || [ "$(fwget b_valid)" = 1 ]; ck $? "the slot that was not being erased is intact" "$(fw)"
	ins "$D" >/dev/null; wend 120; r=$(st)
	case "$r" in *'"state":"done"'*) ck 0 "a complete install afterwards succeeds";; *) ck 1 "complete install after the cuts" "$(field "$r" error)";; esac
	[ "$(fwget a_valid)" = 1 ] && [ "$(fwget b_valid)" = 1 ]; ck $? "both slots valid again" "$(fw)"
}
soak 50 950 "${1:-10}"
soak 900 2200 "${2:-10}"
soak 2500 9000 "${3:-3}"

echo "== 9. clean install afterwards =="
r=$(run "$D"); res "$r"
echo "kernel: $(cat $SYS/stats)"
echo "mcu:    $(cat $SYS/diag)"
echo "py32-ota-check: $pass passed, $fail failed"
[ $fail = 0 ] || exit 1

echo "== 10. the glasses reboot in the middle of an install (last) =="
ins "$D" >/dev/null 2>&1 &
usleep 600000
echo "rebooting now — after boot expect: the bridge in its application, otad idle"
sync; reboot >/dev/null 2>&1 &
exit 0
