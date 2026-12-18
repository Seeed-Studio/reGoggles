#!/bin/sh
# usb-adb-check.sh — the USB port carries the NCM network with adb next to it
# (the default), and adb can be switched off (sys.usb.mode {adb:false}). Runs
# on the glasses as root and re-enumerates USB twice, so run it detached with
# its output in a file:
#
#   (sh /tmp/usb-adb-check.sh > /tmp/usb-adb-check.log 2>&1 &)
#
# Over the USB cable the link drops for a few seconds each time and comes back
# at the same address; over Wi-Fi nothing drops. "The USB host answers" means
# the host's cdc_ncm bound the data interface: the reply comes over NCM.
# The adb side itself (adb devices / adb shell on the host) is checked from
# the host, not here. PASS/FAIL lines; exit 1 when any check failed. Leaves
# adb on.
G=/sys/kernel/config/usb_gadget/g1
MARK=/etc/regoggles/usb-noadb
pass=0; fail=0
ck() { if [ "$1" = 0 ]; then pass=$((pass + 1)); echo "PASS: $2"; else fail=$((fail + 1)); echo "FAIL: $2${3:+ — $3}"; fi; }
query() { ubus call regoggles.system sys.usb.mode '{}' 2>/dev/null | tr -d '\n\t '; }
adb_on() { query | sed -n 's/.*"adb":true.*/on/p;s/.*"adb":false.*/off/p'; }
ip() { query | sed -n 's/.*"ip":"\([0-9.]*\)".*/\1/p'; }
host_ip() { query | sed -n 's/.*"host_ip":"\([0-9.]*\)".*/\1/p'; }
usb0_has() { ifconfig usb0 2>/dev/null | grep -q "inet addr:$1 \|inet $1 "; }
bound() { cat $G/UDC 2>/dev/null | grep -q .; }
# switch adb, then wait for the gadget to be bound again and usb0 to carry its address
switch() {	# on | off
	want=$1
	n0=$(dmesg | wc -l)
	ubus call regoggles.system sys.usb.mode "{\"adb\":$([ "$want" = on ] && echo true || echo false)}" >/dev/null 2>&1
	i=0
	while [ $i -lt 30 ]; do
		sleep 1; i=$((i + 1))
		[ "$(adb_on)" = "$want" ] && bound && usb0_has "$IP" && break
	done
	SWITCH_S=$i
	DM=$(dmesg | tail -n +$((n0 + 1)))
}
IP=$(ip); HOST=$(host_ip)

echo "== 0. before =="
[ -n "$IP" ]; ck $? "sys.usb.mode answers: adb $(adb_on), $IP -> $HOST"
switch on
echo "== 1. adb on (the default) =="
[ "$SWITCH_S" -lt 30 ]; ck $? "switched to adb on and back online in ${SWITCH_S}s (gadget bound, usb0 has $IP)" "adb $(adb_on), bound $(bound && echo yes || echo no), usb0 $(ifconfig usb0 2>/dev/null | grep -o 'inet addr:[0-9.]*')"
[ ! -e $MARK ]; ck $? "no marker $MARK"
[ "$(adb_on)" = on ]; ck $? "sys.usb.mode reports adb on"
[ -e $G/configs/c.1/ffs.adb ]; ck $? "ffs.adb is linked"
[ -e $G/configs/c.1/ncm.usb0 ]; ck $? "ncm.usb0 is linked"
[ "$(cat $G/idVendor)" = 0x18d1 ] && [ "$(cat $G/idProduct)" = 0xd002 ]; ck $? "composite identity $(cat $G/idVendor):$(cat $G/idProduct)"
[ "$(cat $G/bDeviceClass)" = 0xef ] && [ "$(cat $G/bDeviceSubClass)" = 0x02 ] && [ "$(cat $G/bDeviceProtocol)" = 0x01 ]; ck $? "device class ef/02/01 (composite)"
pidof adbd >/dev/null; ck $? "adbd runs (pid $(pidof adbd))"
grep -q " /dev/usb-ffs/adb " /proc/mounts; ck $? "FunctionFS is mounted at /dev/usb-ffs/adb"
ls /dev/usb-ffs/adb/ep1 >/dev/null 2>&1 && ls /dev/usb-ffs/adb/ep2 >/dev/null 2>&1; ck $? "adbd's two endpoints exist"
usb0_has "$IP"; ck $? "usb0 carries $IP"
pidof udhcpd >/dev/null; ck $? "udhcpd runs for the USB host"
ping -c 3 -W 2 "$HOST" >/dev/null 2>&1; ck $? "the USB host answers at $HOST (NCM bound on the host, adb on)"
! echo "$DM" | grep -q "can't bind\|err -19\|config fs: error\|ffs.*failed"; ck $? "no bind error in dmesg" "$(echo "$DM" | grep "can't bind\|err -19\|config fs: error\|ffs.*failed" | head -2 | cut -c1-120)"

echo "== 2. adb off =="
switch off
[ "$SWITCH_S" -lt 30 ]; ck $? "switched to adb off and back online in ${SWITCH_S}s"
[ -e $MARK ]; ck $? "the marker $MARK is there"
[ "$(adb_on)" = off ]; ck $? "sys.usb.mode reports adb off"
[ ! -e $G/configs/c.1/ffs.adb ]; ck $? "ffs.adb is not linked"
[ -e $G/configs/c.1/ncm.usb0 ]; ck $? "ncm.usb0 is linked"
[ "$(cat $G/idVendor)" = 0x0525 ] && [ "$(cat $G/idProduct)" = 0xa4a1 ]; ck $? "identity $(cat $G/idVendor):$(cat $G/idProduct)"
pidof adbd >/dev/null; [ $? != 0 ]; ck $? "adbd does not run"
usb0_has "$IP"; ck $? "usb0 carries $IP"
ping -c 3 -W 2 "$HOST" >/dev/null 2>&1; ck $? "the USB host answers at $HOST"

echo "== 3. adb on once more, over the link that is still up =="
switch on
[ "$SWITCH_S" -lt 30 ]; ck $? "switched to adb on again in ${SWITCH_S}s"
pidof adbd >/dev/null && [ -e $G/configs/c.1/ffs.adb ] && [ -e $G/configs/c.1/ncm.usb0 ]; ck $? "both functions linked, adbd runs"
ping -c 3 -W 2 "$HOST" >/dev/null 2>&1; ck $? "the USB host answers at $HOST"
[ "$(adb_on)" = on ]; ck $? "adb is on at the end (the default)"

echo "=== $pass passed, $fail failed ==="; [ "$fail" = 0 ]
