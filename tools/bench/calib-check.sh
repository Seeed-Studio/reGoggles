#!/bin/sh
# calib-check.sh — this unit's calibration backup: the calib partition, the
# regoggles-calib command and what the boot scripts do with it. Runs on the
# glasses as root, over USB (the Wi-Fi driver is reloaded several times and
# the hotspot is down for about half a minute each time).
#
#   calib-check.sh [keep]
#
# Wi-Fi: the backup is written with wifi set, applied to the driver, cleared,
# written again and left in use; the chip's efuse is only READ (wifi chip) and
# the efuse burn is stopped at its confirmation — nothing is written to efuse.
# Bluetooth: bt save / restore / set round-trip through the companion's
# factory-test commands (ppm is written back as the value it already holds).
# With `keep` the backup made here stays for the boot test; without it the
# backup state from before the run is restored (no backup = none left).
# REGOGGLES_CALIB=<path> tries a copy that is not in the image yet.
# PASS/FAIL lines; exit 1 when any check failed.
C=${REGOGGLES_CALIB:-/usr/sbin/regoggles-calib}
F=/calib/aic8800d80/aic_userconfig_8800d80.txt
L=/lib/firmware/aic8800d80/aic_userconfig_8800d80.txt
B=/calib/wq7036ax/bt.conf
CP=/sys/devices/platform/aic-bsp/aicbsp_info/cpmode
SA=/tmp/calib-check.aic; SB=/tmp/calib-check.bt
pass=0; fail=0
ck() { if [ "$1" = 0 ]; then pass=$((pass + 1)); echo "PASS: $2"; else fail=$((fail + 1)); echo "FAIL: $2${3:+ — $3}"; fi; }
val() { sed -n "s/^$1=//p" "$2" | head -1; }
cm() { sed -n 's/^Current: \([0-9]\).*/\1/p' $CP 2>/dev/null; }
wifi_up() { [ "$(cm)" = 0 ] && [ "$(lsmod | grep -c aic8800)" = 2 ] && [ -e /sys/class/net/wlan0 ]; }
st() { echo "cpmode=$(cm) modules=$(lsmod | grep -c aic8800) $(ls /sys/class/net | tr '\n' ' ')"; }

echo "== 1. the partition and the command =="
grep -q ' /calib ext4 ' /proc/mounts; ck $? "/calib is a real mount of the calib partition" "$(grep ' /calib ' /proc/mounts)"
[ -x $C ]; ck $? "regoggles-calib is executable ($C)"
[ -n "${REGOGGLES_CALIB:-}" ] || { [ -x /usr/sbin/regoggles-calib ]; ck $? "regoggles-calib is in the image"; }
o=$($C status 2>&1); ck $? "status runs" "$o"
echo "$o" | grep -q "^calib partition: .* mounted at /calib"; ck $? "status names the mounted partition" "$o"
[ -f /etc/init.d/S56calib ] && grep -q 'regoggles-calib boot' /etc/init.d/S56calib; ck $? "S56calib starts regoggles-calib boot"
grep -q 'per-board WiFi userconfig applied' /etc/init.d/rc.modules; ck $? "rc.modules hands the backup's file to the driver"

echo "== 2. the state before the run (restored at the end) =="
[ -f $F ] && cp $F $SA; had_a=$?
[ -f $B ] && cp $B $SB; had_b=$?
echo "Wi-Fi backup before: $([ $had_a = 0 ] && echo present || echo none); Bluetooth backup before: $([ $had_b = 0 ] && echo present || echo none)"
if [ $had_a = 0 ]; then base=$F; else base=/rom$L; fi
n_ofst=$(grep -c '^ofst_' $base)

echo "== 3. Wi-Fi backup =="
o=$($C wifi set xtal_cap=2 xtal_cap_fine=31 2>&1); ck $? "wifi set xtal_cap=2 xtal_cap_fine=31" "$o"
[ -f $F ]; ck $? "the backup file exists"
[ "$(val xtal_cap $F)" = 2 ] && [ "$(val xtal_cap_fine $F)" = 31 ]; ck $? "the backup holds xtal_cap=2 xtal_cap_fine=31"
[ "$(grep -c '^ofst_' $F)" = "$n_ofst" ]; ck $? "the base file's $n_ofst power-offset lines are kept"
o=$($C wifi set MAC_ADDR=aa:bb:cc:dd:ee:ff 2>&1); ck $? "wifi set MAC_ADDR=aa:bb:cc:dd:ee:ff" "$o"
[ "$(val MAC_ADDR $F)" = "AA:BB:CC:DD:EE:FF" ]; ck $? "MAC_ADDR is stored in upper case"
$C wifi set MAC_ADDR=aa:bb:cc:dd:ee >/dev/null 2>&1; [ $? != 0 ] && [ "$(val MAC_ADDR $F)" = "AA:BB:CC:DD:EE:FF" ]; ck $? "a five-byte MAC is refused, the backup unchanged"
$C wifi set bogus=1 >/dev/null 2>&1; [ $? != 0 ]; ck $? "an unknown key is refused"
$C wifi set xtal_cap=x >/dev/null 2>&1; [ $? != 0 ]; ck $? "a non-number value is refused"
$C wifi set /etc/hostname >/dev/null 2>&1; [ $? != 0 ]; ck $? "a file that is not a userconfig is refused"

echo "== 4. the chip's efuse, read in test mode =="
o=$($C wifi chip 2>&1); ck $? "wifi chip" "$o"
echo "$o" | grep -q '^efuse frequency calibration'; ck $? "the efuse frequency calibration is read" "$o"
echo "$o" | grep -q '^efuse MAC:'; ck $? "the efuse MAC is read" "$o"
echo "$o" | grep -q 'power offsets in efuse:'; ck $? "the efuse power offsets are read" "$o"
wifi_up; ck $? "test mode is left again (cpmode 0, driver loaded, wlan0 up)" "$(st)"
o=$(echo no | $C wifi burn 2>&1); r=$?
[ $r != 0 ] && echo "$o" | grep -q 'nothing was written'; ck $? "wifi burn stops without the confirmation" "$o"
echo "$o" | grep -q '^  SET_FREQ_CAL '; ck $? "the burn plan lists the backup's frequency calibration" "$o"
wifi_up; ck $? "test mode is left again after the plan" "$(st)"

echo "== 5. the driver uses the backup =="
o=$($C wifi apply 2>&1); ck $? "wifi apply" "$o"
echo "$o" | grep -q 'the backup is in use'; ck $? "apply reports the backup in use" "$o"
[ "$(md5sum < $F)" = "$(md5sum < $L)" ]; ck $? "the driver's file is the backup, byte for byte"
wifi_up; ck $? "the driver is back (cpmode 0, loaded, wlan0 up)" "$(st)"
o=$($C status 2>&1); echo "$o" | grep -q 'in use:    the backup'; ck $? "status: in use = the backup" "$o"

echo "== 6. clear =="
o=$($C wifi clear 2>&1); ck $? "wifi clear" "$o"
[ ! -f $F ]; ck $? "the backup is gone"
[ "$(md5sum < $L)" = "$(md5sum < /rom$L)" ]; ck $? "the driver's file is the image default again"
wifi_up; ck $? "the driver is back (cpmode 0, loaded, wlan0 up)" "$(st)"

echo "== 7. the backup that stays for the boot test =="
o=$($C wifi set xtal_cap=2 xtal_cap_fine=31 2>&1); ck $? "wifi set xtal_cap=2 xtal_cap_fine=31" "$o"
o=$($C wifi apply 2>&1); ck $? "wifi apply" "$o"
[ "$(md5sum < $F)" = "$(md5sum < $L)" ]; ck $? "the driver's file is the backup"

echo "== 8. Bluetooth backup =="
p=$(wq_bt_test wake >/dev/null 2>&1; wq_bt_test ppm read 2>/dev/null); p=${p#OK }
o=$($C bt save 2>&1); ck $? "bt save" "$o"
[ -f $B ] && [ "$(val ppm $B)" = "$p" ]; ck $? "the backup holds the companion's ppm ($p)" "$(cat $B 2>/dev/null | tr '\n' ' ')"
o=$($C bt restore 2>&1); ck $? "bt restore" "$o"
echo "$o" | grep -q 'already agrees'; ck $? "restore writes nothing when they agree" "$o"
o=$($C bt set ppm=$p 2>&1); ck $? "bt set ppm=$p (the value it already holds)" "$o"
[ "$(val ppm $B)" = "$p" ]; ck $? "the backup still holds ppm=$p"
$C bt set ppm=256 >/dev/null 2>&1; [ $? != 0 ]; ck $? "ppm=256 is refused"
$C bt set mac=aa:bb:cc:dd:ee >/dev/null 2>&1; [ $? != 0 ]; ck $? "a five-byte mac is refused"
o=$($C status 2>&1); echo "$o" | grep -q 'agrees with the backup'; ck $? "status: the companion agrees with the backup" "$o"

echo "== 9. what the boot does with it =="
o=$($C boot 2>&1); ck $? "regoggles-calib boot" "$o"
dmesg | grep '\[calib\]' | tail -1 | grep -q 'Bluetooth: the companion already agrees with the backup'; ck $? "dmesg: $(dmesg | grep '\[calib\]' | tail -1 | cut -c1-120)"

echo "== 10. the state from before the run =="
if [ "$1" = keep ]; then
	echo "the backup stays: $(grep -c '^ofst_' $F) power offsets, ppm=$p — reboot to see the boot path apply it"
else
	if [ $had_a = 0 ]; then cp $SA $F; $C wifi apply >/dev/null 2>&1; else $C wifi clear >/dev/null 2>&1; fi
	ck $? "Wi-Fi backup state restored ($([ $had_a = 0 ] && echo 'the previous backup' || echo 'none'))"
	if [ $had_b = 0 ]; then cp $SB $B; ck $? "the previous Bluetooth backup is back"; else rm -f $B; ck $? "no Bluetooth backup is left"; fi
	wifi_up; ck $? "the driver is up at the end" "$(st)"
fi
rm -f $SA $SB

echo "=== $pass passed, $fail failed ==="; [ "$fail" = 0 ]
