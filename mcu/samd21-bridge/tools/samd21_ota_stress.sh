#!/bin/bash
# samd21_ota_stress.sh — host-side driver for the SAMD21 OTA stress and
# power-cut campaign. Plan: doc/mcu/02-SAMD21-OTA-压力与断电测试.md.
#   T1  N alternating installs through otad (default 10), alternating
#       build variants per slot so every install writes NEW content
#   T2  wrong-slot (active-slot) image rejected up front
#   T3  power-cut windows, TIMED fire-first: the WQ's wq_reset needs ~4.5 s
#       from write to rail drop and the install runs ~4.2 s, so the reset is
#       fired BEFORE the install (sleep 4/3/2/1/0 -> rail at ~0.3/1.5/2.5/
#       3.5/4.5 s into it) plus one post-completion cut
#   T4  CRC-valid bad image -> bootlimit rollback (the crash-looping app
#       self-resets, so the rollback needs no host power cuts)
#   T5  final state verification
# One PASS/FAIL line per case; nonzero exit if anything failed. The board
# is power-cycled repeatedly — run from a host with adb and the WQ link up.
# Companion scripts: samd21_ota_cut.sh (on /mnt/UDISK), samd21_ota_badimage.py.
#
# Board-side ubus calls from this script: the remote shell must SEE
# backslash-escaped quotes so it hands ubus valid JSON; host-side that means
# \\\" inside double quotes. adb shell output carries \r — strip it.
set -u
TOOLS=$(cd "$(dirname "$0")" && pwd)
WS=$(cd "$TOOLS/../../../.." && pwd)      # regoggles workspace root
IMG_A1="$WS/mcu-flash/samd21-stress-slotA-a1.bin"
IMG_A3="$WS/mcu-flash/samd21-stress-slotA-a3.bin"
IMG_B2="$WS/mcu-flash/samd21-stress-slotB-b2.bin"
IMG_B4="$WS/mcu-flash/samd21-stress-slotB-b4.bin"
BAD_B="$WS/mcu-flash/samd21-stress-badB.bin"
ROUNDS=${1:-10}
BIDA1=$((16#202612A1)); BIDA3=$((16#202612A3))
BIDB2=$((16#202612B2)); BIDB4=$((16#202612B4))
WQR='/sys/bus/serial/drivers/wq7036/serial0-0/wq_reset'
CUT_LOCAL="$TOOLS/samd21_ota_cut.sh"
CUT_BOARD='/mnt/UDISK/samd21_ota_cut.sh'
MARK='/mnt/UDISK/ota-cut-fired.txt'
PASS=0; FAIL=0
# variant bookkeeping: what each slot currently holds (host-side truth)
cur_a=$BIDA1
cur_b=$BIDB2

note() { echo "[$(date +%H:%M:%S)] $*"; }
ok()   { echo "PASS: $*"; PASS=$((PASS + 1)); }
bad()  { echo "FAIL: $*"; FAIL=$((FAIL + 1)); }
bsh()  { adb shell "$@" 2>/dev/null | tr -d '\r'; }

# raw single-register read straight off the bus (no daemon involvement)
rreg() { bsh "i2ctransfer -f -y 1 w1@0x21 $1 r1@0x21"; }
APP_VER="0x23"   # RG_APP_PROTO_VERSION of the images built from this tree

# status snapshot -> k=v lines; booleans -> 0/1
stat_() {
	bsh "ubus call regoggles.ota ota.samd21.status" | python3 -c '
import json, sys
try:
    d = json.load(sys.stdin)
except Exception:
    print("present=0")
    raise SystemExit
for k in ("present", "version", "build_id", "fw_state", "boot_count",
          "in_boot", "active_slot", "slot_a_ok", "slot_b_ok", "link"):
    v = d.get(k)
    if v is not None:
        if isinstance(v, bool):
            v = 1 if v else 0
        print("%s=%s" % (k, v))
i = d.get("install") or {}
for k in ("state", "install_id", "pct", "stage", "error"):
    if k in i:
        print("i_%s=%s" % (k, i[k]))
' 2>/dev/null
}
field() { stat_ | sed -n "s/^$1=//p" | head -n 1; }

wait_boot() {
	for i in $(seq 1 30); do
		st=$(adb get-state 2>/dev/null)
		[ "$st" = "device" ] && break
		sleep 10
	done
	for i in 1 2 3 4 5 6; do
		bsh 'ubus list 2>/dev/null | grep -q regoggles.ota' && break
		sleep 10
	done
	sleep 5
}

ubus_install() {   # $1 board path
	adb shell "ubus call regoggles.ota ota.samd21.install {\\\"path\\\":\\\"$1\\\"} 2>&1" 2>/dev/null | tr -d '\r'
}

# install one image end-to-end; 0 = done, 1 = failed/rejected, 2 = timeout
install_image() {   # $1 host image  $2 board path  $3 timeout_s (default 30)
	local img=$1 dst=$2 tmo=${3:-30} i=0 reply
	adb push "$img" "$dst" >/dev/null 2>&1 || { echo "push $img failed"; return 9; }
	reply=$(ubus_install "$dst")
	if ! printf '%s' "$reply" | grep -q accepted; then
		note "install rejected: $reply"
		return 1
	fi
	while [ $i -lt $((tmo / 2)) ]; do
		st=$(field i_state)
		[ "$st" = "done" ] && return 0
		[ "$st" = "failed" ] && { note "install failed: $(field i_error)"; return 1; }
		sleep 2; i=$((i + 1))
	done
	note "install timeout after ${tmo}s (state=$(field i_state) pct=$(field i_pct))"
	return 2
}

verify_running() {   # $1 expected slot A|B  $2 expected build id  $3 label
	local label=$3 problems="" links adc ver
	[ "$(field active_slot)" = "$1" ] || problems="$problems active_slot=$(field active_slot)!=$1"
	[ "$(field in_boot)" = "0" ] || problems="$problems in_boot=$(field in_boot)"
	[ "$(field build_id)" = "$2" ] || problems="$problems build_id=$(field build_id)!=$2"
	links=$(bsh 'cat /sys/class/i2c-adapter/i2c-4/name')
	[ "$links" = "samd21-bridge-fwd" ] || problems="$problems i2c4=$links"
	adc=$(bsh 'cat /sys/bus/iio/devices/iio:device*/in_voltage0_raw 2>/dev/null | head -n 1')
	case "$adc" in ''|*[!0-9]*) problems="$problems adc=$adc";; esac
	ver=$(bsh 'cat /sys/bus/i2c/devices/1-0021/version')
	[ "$ver" = "2.1" ] || problems="$problems sysfs_version=$ver"
	if [ -n "$problems" ]; then
		bad "$label:$problems"
		return 1
	fi
	ok "$label: slot=$1 build=$2 i2c4/adc/sysfs ok"
	return 0
}

# pick the NEXT variant for a slot (content must differ from what it holds)
next_var() {   # $1 'A' or 'B' -> sets IMG (host path) and NVAR (build id)
	case $1 in
	A)	if [ "$cur_a" = "$BIDA1" ]; then IMG=$IMG_A3; NVAR=$BIDA3
		else IMG=$IMG_A1; NVAR=$BIDA1; fi ;;
	B)	if [ "$cur_b" = "$BIDB2" ]; then IMG=$IMG_B4; NVAR=$BIDB4
		else IMG=$IMG_B2; NVAR=$BIDB2; fi ;;
	esac
}

# the install always targets the INACTIVE slot
inactive_slot() {   # echoes the slot letter NOT currently active
	local a; a=$(field active_slot)
	[ "$a" = "A" ] && echo B || echo A
}

install_and_verify() {   # $1 target slot  $2 label
	local tgt=$1 label=$2 dst img bid
	next_var "$tgt"; img=$IMG; bid=$NVAR
	dst="/mnt/UDISK/regoggles-upload-s21-${tgt,,}.swu"
	install_image "$img" "$dst" || { bad "$label: install did not finish"; return 1; }
	if [ "$tgt" = "A" ]; then cur_a=$bid; else cur_b=$bid; fi
	verify_running "$tgt" "$bid" "$label" || return 1
	local gone
	gone=$(bsh "ls $dst 2>&1 | grep -c 'No such'")
	[ "$gone" = "1" ] || note "note: $label spool file kept"
	return 0
}

# one T3 window: fire-first timed cut, detect the power cycle, verify, recover
run_window() {   # $1 sleep_s (4|3|2|1|0)  $2 label-suffix
	local s=$1 tag=$2 tgt img dst bid fired cutpid st act old_active marker regs
	# the module must be healthy (in the app) before the window
	if [ "$(field in_boot)" != "0" ] || [ "$(field present)" != "1" ]; then
		note "T3/$tag: module not in app mode, recovery install first"
		install_and_verify "$(inactive_slot)" "T3/$tag pre-recovery" || {
			bad "T3/$tag: cannot reach app mode"; return; }
	fi
	tgt=$(inactive_slot)
	old_active=$(field active_slot)
	next_var "$tgt"; img=$IMG; bid=$NVAR
	dst="/mnt/UDISK/regoggles-upload-s21-${tgt,,}.swu"
	adb push "$img" "$dst" >/dev/null 2>&1
	adb push "$CUT_LOCAL" "$CUT_BOARD" >/dev/null 2>&1
	bsh "rm -f $MARK" >/dev/null 2>&1
	note "T3/$tag: active=$old_active target=$tgt build=$(printf '%x' "$bid"), fire reset then install after ${s}s"
	adb shell "sh $CUT_BOARD $s $dst" >/tmp/ota-cut-out.$$ 2>&1 &
	cutpid=$!
	fired=0
	for i in $(seq 1 40); do
		sleep 2
		st=$(adb get-state 2>/dev/null)
		if [ -z "$st" ] || [ "$st" != "device" ]; then fired=1; break; fi
		kill -0 "$cutpid" 2>/dev/null || { fired=0; break; }
	done
	if [ "$fired" != "1" ]; then
		wait "$cutpid"; local rc=$?
		note "T3/$tag: rail did not drop (rc=$rc): $(head -n 1 /tmp/ota-cut-out.$$)"
		bad "T3/$tag: power cut did not happen"
		rm -f /tmp/ota-cut-out.$$
		install_and_verify "$tgt" "T3/$tag fallback-install" || true
		return
	fi
	rm -f /tmp/ota-cut-out.$$
	note "T3/$tag: rail dropped, waiting for the board"
	wait_boot
	marker=$(bsh "cat $MARK 2>/dev/null")
	[ -n "$marker" ] && note "T3/$tag: marker: $marker"
	# raw register forensics: the module must answer at all
	local ver fw bc cf
	ver=$(rreg 0x01); fw=$(rreg 0x06); bc=$(rreg 0x08); cf=$(rreg 0x0D)
	regs="VER=$ver FW=$fw BC=$bc CFG=$cf"
	note "T3/$tag: raw regs: $regs"
	if [ -z "$ver" ]; then
		bad "T3/$tag: module not answering after power cut ($regs)"
		note "T3/$tag: attempting recovery install"
		install_and_verify "$tgt" "T3/$tag recovery" || true
		return
	fi
	act=$(field active_slot)
	local ib=$(field in_boot)
	# classification: pre-ACTIVATE cut leaves the OLD slot active;
	# post-ACTIVATE leaves the NEW one. Either is a safe outcome.
	if [ "$act" = "$old_active" ]; then
		ok "T3/$tag: pre-ACTIVATE cut confirmed (active=$act, $regs)"
	elif [ "$act" = "$tgt" ] && [ "$ib" = "0" ]; then
		ok "T3/$tag: post-ACTIVATE cut (active=$act, $regs)"
	else
		bad "T3/$tag: unexpected post-cut state active=$act in_boot=$ib ($regs)"
	fi
	# the interrupted target never activated: its variant bookkeeping stays
	# unchanged, so the recovery installs a fresh variant there
	install_and_verify "$(inactive_slot)" "T3/$tag recovery" || true
	bsh "rm -f $MARK" >/dev/null 2>&1
}

# post-completion cut: install fully, THEN power-cycle the board
run_post_cut() {
	local tgt bid
	note "T3/post-done: install completes, then the board power-cycles"
	if ! install_and_verify "$(inactive_slot)" "T3/post-done install"; then
		return
	fi
	bsh "echo 1 > $WQR" >/dev/null 2>&1
	# the rail drops ~4.5 s after the write: wait for adb to GO AWAY first,
	# otherwise every read lands in the reboot window
	for i in $(seq 1 8); do
		st=$(adb get-state 2>/dev/null)
		if [ -z "$st" ] || [ "$st" != "device" ]; then break; fi
		sleep 2
	done
	wait_boot
	if [ "$(rreg 0x01)" = "$APP_VER" ]; then
		ok "T3/post-done: module up after power cycle (active=$(field active_slot) build=$(field build_id))"
	else
		bad "T3/post-done: module not answering (VER=$(rreg 0x01))"
	fi
	install_and_verify "$(inactive_slot)" "T3/post-done recovery" || true
}

# ─── preflight ───────────────────────────────────────────────
for f in "$IMG_A1" "$IMG_A3" "$IMG_B2" "$IMG_B4" "$CUT_LOCAL"; do
	[ -f "$f" ] || { echo "missing $f"; exit 1; }
done
adb get-state >/dev/null 2>&1 || { echo "board not connected"; exit 1; }
adb push "$CUT_LOCAL" "$CUT_BOARD" >/dev/null 2>&1
[ "$(field present)" = "1" ] || { echo "module not present (otad status)"; exit 1; }
note "campaign start: active=$(field active_slot) build=$(field build_id) fw_state=$(field fw_state)"
# resync the variant bookkeeping with whatever is actually running
case "$(field build_id)" in
"$BIDA3") cur_a=$BIDA3 ;;
"$BIDB4") cur_b=$BIDB4 ;;
esac

# ─── T1: alternating installs with alternating variants ───────
note "=== T1: $ROUNDS alternating installs (otad path) ==="
for r in $(seq 1 "$ROUNDS"); do
	install_and_verify "$(inactive_slot)" "T1 round $r" || { note "T1 aborted"; break; }
done

# ─── T2: active-slot image rejected up front ──────────────────
note "=== T2: wrong-slot image rejected up front ==="
active=$(field active_slot)
if [ "$active" = "A" ]; then wrong=$IMG_A1; wrongdst='/mnt/UDISK/regoggles-upload-s21-wronga.swu'
else wrong=$IMG_B2; wrongdst='/mnt/UDISK/regoggles-upload-s21-wrongb.swu'; fi
adb push "$wrong" "$wrongdst" >/dev/null 2>&1
reply=$(ubus_install "$wrongdst")
sleep 4
err=$(field i_error); state=$(field i_state)
if [ "$state" = "failed" ] && printf '%s' "$err" | grep -q "reset vector"; then
	if [ "$(field in_boot)" = "0" ]; then
		ok "T2: rejected up front, module untouched ($err)"
	else
		bad "T2: rejected but module bounced to the bootloader"
	fi
else
	bad "T2: expected vector rejection, got state=$state err=$err"
fi
[ "$(field active_slot)" = "$active" ] || bad "T2: active slot changed"

# ─── T3: timed fire-first power-cut windows ───────────────────
note "=== T3: power-cut windows (wq_reset fired BEFORE the install) ==="
run_window 4 handover
run_window 3 early
run_window 2 mid
run_window 1 late
run_window 0 boundary
run_post_cut

# ─── T4: CRC-valid bad image -> bootlimit rollback ────────────
note "=== T4: bad-image rollback drill ==="
if [ "$(field active_slot)" != "A" ]; then
	install_and_verify A "T4 pre: install A" || bad "T4: cannot reach A-active state"
fi
next_var B; python3 "$TOOLS/samd21_ota_badimage.py" "$IMG" "$BAD_B" || bad "T4: bad image not generated"
install_image "$BAD_B" '/mnt/UDISK/regoggles-upload-s21-bad.swu' 60
rc=$?
err=$(field i_error)
if [ $rc -eq 1 ] && printf '%s' "$err" | grep -qE "never came up|active slot"; then
	ok "T4: install failed with a rollback signature ($err)"
else
	bad "T4: unexpected install result rc=$rc err=$err"
fi
note "T4: bad app should crash-loop and self-rollback; checking module state"
if [ "$(rreg 0x01)" = "$APP_VER" ]; then
	act=$(field active_slot); bid=$(field build_id); bc=$(field boot_count)
	if [ "$act" = "A" ]; then
		ok "T4: rolled back autonomously (active=A build=$(printf '%x' "$bid") boot_count=$bc)"
	else
		bad "T4: module alive but active=$act (expected A)"
	fi
else
	bad "T4: module not answering after bad-image drill (VER=$(rreg 0x01))"
	note "T4: power-cycling up to 3 times to drive the bootlimit"
	for c in 1 2 3; do
		bsh "echo 1 > $WQR" >/dev/null 2>&1
		wait_boot
		[ "$(rreg 0x01)" = "$APP_VER" ] && break
	done
	if [ "$(rreg 0x01)" = "$APP_VER" ] && [ "$(field active_slot)" = "A" ]; then
		ok "T4: rolled back after $c power cuts"
	else
		bad "T4: module never came back — brick criteria met, SWD recovery required"
	fi
fi
note "T4: cleanup — reinstall a good image to the bad slot"
install_and_verify "$(inactive_slot)" "T4 cleanup" || true

# ─── T5: final state ──────────────────────────────────────────
note "=== T5: final state ==="
active=$(field active_slot)
if [ "$active" = "A" ]; then bid=$cur_a; else bid=$cur_b; fi
verify_running "$active" "$bid" "T5 final" || true
sa=$(field slot_a_ok); sb=$(field slot_b_ok)
if [ "$sa" = "1" ] && [ "$sb" = "1" ]; then ok "T5: both slots registered valid"; else bad "T5: slots a=$sa b=$sb"; fi

note "campaign summary: PASS=$PASS FAIL=$FAIL (rounds=$ROUNDS, 6 cut windows, rollback drill)"
[ "$FAIL" = "0" ] || exit 1
exit 0
