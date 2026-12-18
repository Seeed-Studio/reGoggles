#!/bin/sh
# cam-cycles.sh — back-to-back stream / record cycles on one camera: the
# camera-recovery scene. A TWI failure at stream-on used to fail the start
# or leave a stream that never delivers frames. Runs on the V881 (ubus as
# root, plain sh).
#
#   cam-cycles.sh [cam] [cycles] [stream|record]
#
# Default: camera-2 (cam 1), 16 cycles, record. Every cycle must produce
# frames within WAIT_S seconds; a start that is refused or a stream without
# frames is a FAIL. Prints the kernel's TWI error count and the bridge
# driver's counters before and after, so a run can show "zero bus errors".
# The recordings of the test are deleted at the end. Exit 1 when a cycle failed.
CAM=${1:-1}
N=${2:-16}
MODE=${3:-record}
WAIT_S=${WAIT_S:-15}
SYS=/sys/bus/i2c/devices/1-0011
ROOT=/mnt/UDISK/recordings
pass=0; fail=0

j() { ubus call regoggles.camera camera.status | tr -d '\n\t '; }
camst() { j | sed 's/{"id":/\n{"id":/g' | grep '^{"id":'$CAM',' | head -1; }
field() { sed -n "s/.*\"$1\":\([^,}]*\).*/\1/p"; }
frames() { camst | field frames; }
active() { camst | field active; }
twi() { dmesg | grep -c 'Timeout when sending 9th SCL clk'; }
stat() { cat $SYS/stats 2>/dev/null | tr ' ' '\n' | grep "^$1=" | cut -d= -f2; }

echo "cam-cycles: cam $CAM, $N cycles, $MODE; start: $(cat $SYS/fw_state 2>/dev/null)"
twi0=$(twi); be0=$(stat bus_err); re0=$(stat retried); na0=$(stat nack); to0=$(stat timeout)
i=0
while [ $i -lt $N ]; do
	i=$((i + 1))
	DIR=$ROOT/cc$CAM-$$-$i          # a session dir: one flat name, it must exist
	mkdir -p "$DIR"
	t0=$(cut -d' ' -f1 /proc/uptime)
	case "$MODE" in
	record) out=$(ubus call regoggles.camera camera.record.start "{\"cam\":$CAM,\"dir\":\"$DIR\"}" 2>&1 | tr -d '\n\t') ;;
	*)      out=$(ubus call regoggles.camera camera.stream.start "{\"cam\":$CAM,\"sinks\":[\"rtsp\"]}" 2>&1 | tr -d '\n\t') ;;
	esac
	case "$out" in
	*'record_id'*|*'session_id'*) ;;              # anything else is ubus's "Command failed"
	*) echo "FAIL cycle $i: start refused — $out"; fail=$((fail + 1))
	   [ "$MODE" = record ] && ubus call regoggles.camera camera.record.stop '{}' >/dev/null 2>&1
	   ubus call regoggles.camera camera.stream.stop "{\"cam\":$CAM}" >/dev/null 2>&1
	   usleep 2000000; continue ;;
	esac
	ok=0; w=0
	while [ $w -lt $WAIT_S ]; do
		usleep 1000000; w=$((w + 1))
		f=$(frames); a=$(active)
		case "$f" in ''|*[!0-9]*) f=0 ;; esac
		[ "$a" = true ] && [ "$f" -gt 0 ] && { ok=1; break; }
	done
	dur=$(awk "BEGIN{printf \"%.0f\", $(cut -d' ' -f1 /proc/uptime) - $t0}")
	if [ $ok = 1 ]; then
		pass=$((pass + 1)); echo "PASS cycle $i: frames after ${dur}s"
	else
		fail=$((fail + 1)); echo "FAIL cycle $i: no frames in ${WAIT_S}s — $(camst)"
	fi
	case "$MODE" in
	record) ubus call regoggles.camera camera.record.stop '{}' >/dev/null 2>&1 ;;
	*)      ubus call regoggles.camera camera.stream.stop "{\"cam\":$CAM}" >/dev/null 2>&1 ;;
	esac
	usleep 1500000
	[ "$MODE" = record ] && rm -rf "$DIR"
done
twi1=$(twi); be1=$(stat bus_err); re1=$(stat retried); na1=$(stat nack); to1=$(stat timeout)
echo "kernel TWI timeouts to any device: $((twi1 - twi0))   bridge: bus_err +$((be1 - be0)) retried +$((re1 - re0)) sensor-nack +$((na1 - na0)) mailbox-timeout +$((to1 - to0))"
echo "cam-cycles: $pass passed, $fail failed"
[ $fail = 0 ] || exit 1
