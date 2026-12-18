#!/bin/sh
# samd21-ota-check.sh — the SAMD21 IO-module upgrade through otad, on the V881.
#
#   samd21-ota-check.sh [rounds]
#
# Alternating installs of the image's firmware package (each one takes the
# INACTIVE slot's image from it and flips), a package with the two slot
# images swapped, a bare slot image, a corrupt and a truncated package
# refused with the module untouched, a cancelled install recovered by the
# next one, and both slots valid in the end. The module must be plugged in.
# PASS/FAIL lines; exit 1 when any check failed. Do not unplug the module
# while it runs.
ROUNDS=${1:-6}
FW=/usr/share/regoggles/firmware
T=/tmp/samd21-ota-check
pass=0; fail=0
ck() { if [ "$1" = 0 ]; then pass=$((pass + 1)); echo "PASS: $2"; else fail=$((fail + 1)); echo "FAIL: $2${3:+ — $3}"; fi; }
# whitespace stripped: ubus prints "key": value, the patterns below have none
ub() { ubus call regoggles.ota "$1" "$2" 2>&1 | tr -d '\n\t '; }
st() { ub ota.samd21.status '{}'; }
str() { echo "$1" | sed -n "s/.*\"$2\":\"\([^\"]*\)\".*/\1/p" | head -1; }
num() { echo "$1" | sed -n "s/.*\"$2\":\([0-9]*\).*/\1/p" | head -1; }
bool() { echo "$1" | sed -n "s/.*\"$2\":\(true\|false\).*/\1/p" | head -1; }
slot() { str "$(st)" active_slot; }
# after a refused image the module resets: wait until the application answers again
back() { k=0; while [ $k -lt 60 ]; do case "$(st)" in *'"present":true'*'"in_boot":false'*) return 0;; esac; usleep 250000; k=$((k + 1)); done; return 1; }
state() { echo "$(st)" | sed -n 's/.*"install":{"state":"\([a-z]*\)".*/\1/p' | head -1; }
wend() { k=0; while [ $k -lt "$1" ]; do case "$(state)" in installing) usleep 500000; k=$((k + 1));; *) break;; esac; done; }
PKG=$FW/samd21.bin     # the image's firmware package: both slot images behind one header
# wait for idle, install, wait for the end: sets R = the final status
run() { wend 120; ub ota.samd21.install "{\"path\":\"$1\"}" > /dev/null; wend 240; R=$(st); }
ok_after() {     # $1 = what, $2 = slot expected afterwards
	run "$2"
	s=$(str "$R" active_slot); b=$(bool "$R" in_boot); l=$(str "$R" link); bid=$(num "$R" build_id); e=$(str "$R" error)
	ck 0 "install $(basename $2): state $(state), slot $s, in_boot $b, link $l, build $bid${e:+, error: $e}"
	case "$R" in *'"state":"done"'*) ck 0 "$1: done";; *) ck 1 "$1: done" "$(str "$R" error)"; return 1;; esac
	[ "$s" = "$3" ] && ck 0 "$1: runs from slot $3" || ck 1 "$1: runs from slot $3" "slot $s"
	[ "$b" = false ] && [ "$l" = ok ] && ck 0 "$1: application answers" || ck 1 "$1: application answers" "in_boot $b link $l"
	[ "$bid" = "$BID0" ] && ck 0 "$1: build id unchanged" || ck 1 "$1: build id unchanged" "$bid"
	case "$R" in *"slot_$(echo $3 | tr AB ab)_ok\":1"*) ck 0 "$1: slot $3 marked valid";; *) ck 1 "$1: slot $3 marked valid";; esac
}
# a refused image: the install ends with an error and the slot does not move
refused() {     # $1 = what, $2 = path
	s0=$(slot)
	run "$2"
	s=$(str "$R" active_slot); b=$(bool "$R" in_boot); e=$(str "$R" error)
	case "$R" in *'"state":"done"'*) ck 1 "$1: refused" "it ran to done";; *) ck 0 "$1: refused${e:+ — $e}";; esac
	back; b=$(bool "$(st)" in_boot); s=$(slot)
	[ "$s" = "$s0" ] && [ "$b" = false ] && ck 0 "$1: module keeps running slot $s0" || ck 1 "$1: module keeps running slot $s0" "slot $s in_boot $b"
}

mkdir -p $T
S=$(st)
BID0=$(num "$S" build_id)
echo "== module: $(str "$S" fw), slot $(str "$S" active_slot), build $BID0, bundled $(str "$S" version) ($([ -f $PKG ] && echo package in the image || echo MISSING: $PKG))G))"
case "$S" in *'"present":true'*) [ -n "$BID0" ] && ck 0 "module answering at 0x21" || ck 1 "module answering at 0x21" "no build id";;
	*) ck 1 "module answering at 0x21" "$S"; echo "=== $pass passed, $fail failed ==="; exit 1;; esac

n=1
while [ $n -le $ROUNDS ]; do
	s0=$(slot); [ "$s0" = A ] && want=B || want=A
	ok_after "round $n" "$PKG" "$want"
	n=$((n + 1))
done

echo "== damaged packages"
python3 - $PKG $T <<'PY'
import struct, sys, zlib
src, out = sys.argv[1], sys.argv[2]
d = open(src, 'rb').read()
ao, al, bo, bl = struct.unpack_from('<IIII', d, 12)
sw = bytearray(d)
struct.pack_into('<IIII', sw, 12, bo, bl, ao, al)          # the two records exchanged
struct.pack_into('<I', sw, 28, zlib.crc32(bytes(sw[:28])) & 0xffffffff)
open(out + '/swapped.bin', 'wb').write(sw)
open(out + '/bare.bin', 'wb').write(d[ao:ao + al])          # one slot image, no package
co = bytearray(d)
for off in (ao, bo):                                        # 4 bytes inside each record
    co[off + 8192:off + 8196] = b'\125\125\125\125'
struct.pack_into('<I', co, 28, zlib.crc32(bytes(co[:28])) & 0xffffffff)
open(out + '/corrupt.bin', 'wb').write(co)
PY
head -c 3000 $PKG > $T/truncated.bin
refused "package with the slot images swapped" $T/swapped.bin
refused "bare slot image (no package)" $T/bare.bin
refused "corrupt payload" $T/corrupt.bin
refused "truncated package" $T/truncated.bin

echo "== cancelled install, then recovered by the next one"
s0=$(slot)
wend 120
ub ota.samd21.install "{\"path\":\"$PKG\"}" > /dev/null
usleep 150000
ID=$(num "$(st)" install_id)
c=$(ub ota.cancel "{\"install_id\":$ID}")
wend 120
back
R=$(st); e=$(str "$R" error)
case "$c" in *'"cancelled":1'*) ck 0 "cancel accepted (install $ID)";; *) ck 1 "cancel accepted (install $ID)" "$c";; esac
case "$R" in *'"state":"done"'*) ck 1 "the cancelled install stopped" "it ran to done";; *) ck 0 "the cancelled install stopped${e:+ — $e}";; esac
s=$(slot); b=$(bool "$(st)" in_boot)
[ "$s" = "$s0" ] && [ "$b" = false ] && ck 0 "after the cancel: module keeps running slot $s0" || ck 1 "after the cancel: module keeps running slot $s0" "slot $s in_boot $b"
s0=$(slot); [ -z "$s0" ] && s0=unknown
[ "$s0" = A ] && want=B || want=A
ok_after "recovering install" "$PKG" "$want"

echo "== final state"
R=$(st)
case "$R" in *'"slot_a_ok":1'*'"slot_b_ok":1'*) ck 0 "both slots valid";; *) ck 1 "both slots valid" "$(echo "$R" | cut -c1-200)";; esac
V=$(ubus call regoggles.system sys.versions 2>&1 | tr -d '\n\t ')
SV=$(echo "$V" | sed -n 's/.*"samd21":{\([^}]*\)}.*/\1/p' | head -1)
case "$SV" in *'"update_available":false'*) ck 0 "sys.versions: the running build is the image's ($SV)";;
	"") ck 1 "sys.versions: no samd21 block" "$SV";;
	*) ck 1 "sys.versions: the running build is the image's" "$SV";; esac
rm -rf $T
echo "=== $pass passed, $fail failed ==="
[ $fail = 0 ]
