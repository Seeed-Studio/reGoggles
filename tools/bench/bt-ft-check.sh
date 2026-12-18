#!/bin/sh
# bt-ft-check.sh — the Bluetooth factory-test commands of the companion, sent
# from the V881 with /usr/sbin/wq_bt_test (CTRL 0x46, plaintext). Runs on the
# V881 as root.
#
#   bt-ft-check.sh [full]
#
# Default: read-only commands — capability bits, help, wake, cap get,
# ppm read, mac read, btmac read, three commands that must be refused
# (ppm read answers ERR 11 while the board has never stored a PPM).
# `full` adds the non-signalling sequence of the calibration flow at the
# lowest power level (BT and BLE transmit on/off, receive on/off/count on the
# middle channels) and ends with the reboot that closes a factory session:
# from `nonsig on` on, the companion's application side is in factory-test
# mode and ignores every application message (BT, audio) until it is
# restarted — on this board the glasses restart together with the companion,
# so the default run afterwards is the check of the state after the reboot.
# Nothing is written to flash: no cap set, ppm write, mac write, oem unlock.
# PASS/FAIL lines; exit 1 when any check failed.
W=/sys/devices/platform/soc@3000000/2500800.uart/serial0/serial0-0
MAC='OK ??:??:??:??:??:??'
pass=0; fail=0
ck() { if [ "$1" = 0 ]; then pass=$((pass + 1)); echo "PASS: $2"; else fail=$((fail + 1)); echo "FAIL: $2${3:+ — $3}"; fi; }
bt() { ubus call regoggles.bt bt.status 2>&1 | tr -d '\n\t '; }
field() { echo "$1" | sed -n "s/.*\"$2\":\"\{0,1\}\([^,\"]*\)\"\{0,1\}.*/\1/p"; }
capof() { echo "$1" | sed -n 's/.*"cap":\([0-9]*\).*/\1/p'; }
# one factory-test command: FT_OUT = reply text, FT_RC = exit code
ft() { FT_OUT=$(wq_bt_test "$@" 2>&1); FT_RC=$?; }
ok() { ft "$@"; [ "$FT_RC" = 0 ] && case "$FT_OUT" in OK*) return 0 ;; esac; return 1; }
num() { ft "$@"; [ "$FT_RC" = 0 ] || return 1; FT_VAL=${FT_OUT#OK }; case "$FT_VAL" in ''|*[!0-9]*) return 1 ;; esac; [ "$FT_VAL" -le 65535 ]; }
refused() { ft "$@"; [ "$FT_RC" != 0 ] && case "$FT_OUT" in ERR*) return 0 ;; esac; return 1; }

[ -x /usr/sbin/wq_bt_test ]; ck $? "wq_bt_test is in the image"

echo "== 1. capability =="
s=$(bt); cap=$(capof "$s"); fw=$(field "$s" fw)
[ -n "$cap" ]; ck $? "bt.status answers (companion fw $fw)" "$s"
[ -n "$cap" ] && [ $((cap & 32768)) != 0 ]; ck $? "cap bit15: plaintext factory-test commands (cap $cap)"
[ -n "$cap" ] && [ $((cap & 65536)) != 0 ]; ck $? "cap bit16: GTP pass-through (cap $cap)"

echo "== 2. read-only commands =="
ok help; ck $? "help → $FT_OUT"
ok wake; ck $? "wake → $FT_OUT" "rc $FT_RC, no reply = timeout"
num cap get; ck $? "cap get → $FT_OUT"
ft ppm read
case "$FT_OUT" in
"OK "*) ck 0 "ppm read (flash) → $FT_OUT" ;;
"ERR 11") ck 0 "ppm read (flash) → $FT_OUT: nothing stored, an uncalibrated board" ;;
*) ck 1 "ppm read" "rc $FT_RC, '$FT_OUT'" ;;
esac
ft mac read
case "$FT_OUT" in $MAC) ck 0 "mac read (OEM partition) → $FT_OUT" ;; *) ck 1 "mac read" "rc $FT_RC, '$FT_OUT'" ;; esac
ft btmac read
case "$FT_OUT" in $MAC) ck 0 "btmac read (running) → $FT_OUT" ;; *) ck 1 "btmac read" "rc $FT_RC, '$FT_OUT'" ;; esac
active=$(echo "$s" | sed -n 's/.*"mac":"\([^"]*\)".*/\1/p' | tr a-f A-F)
[ "${FT_OUT#OK }" = "$active" ]; ck $? "the running address is the one bt.status reports ($active)"
refused nosuchcmd; ck $? "an unknown command is refused → $FT_OUT"
refused bt tx on DH5 79 5; ck $? "BT channel 79 is refused → $FT_OUT"
refused ble tx on 1M 40 5; ck $? "BLE channel 40 is refused → $FT_OUT"

[ "$1" = full ] || { echo "=== $pass passed, $fail failed ==="; [ "$fail" = 0 ]; exit; }

echo "== 3. non-signalling sequence (lowest power level) =="
ok nonsig on; ck $? "nonsig on → $FT_OUT"
ok bt tx on DH5 39 0; ck $? "BT TX on, DH5 CH39 → $FT_OUT"
ok bt tx off DH5 39 0; ck $? "BT TX off → $FT_OUT"
ok bt rx on 39; ck $? "BT RX on CH39 → $FT_OUT"
usleep 300000
ok bt rx off 39; ck $? "BT RX off → $FT_OUT"
num bt rx cnt; ck $? "BT RX count → $FT_OUT (no instrument: 0 is fine)"
ok ble tx on 1M 19 0; ck $? "BLE TX on, 1M CH19 → $FT_OUT"
ok ble tx off 1M 19 0; ck $? "BLE TX off → $FT_OUT"
ok ble rx on 1M 19; ck $? "BLE RX on CH19 → $FT_OUT"
usleep 300000
ok ble rx off 1M 19; ck $? "BLE RX off → $FT_OUT"
num ble rx cnt; ck $? "BLE RX count → $FT_OUT"
num cap get; ck $? "cap get inside non-signalling → $FT_OUT"
ok nonsig off; ck $? "nonsig off → $FT_OUT"

ok wake; ck $? "factory-test commands still answer after nonsig off → $FT_OUT"
r=$(cat $W/bt_pair_window 2>&1)
case "$r" in *"timed out"*) ck 0 "the application side stays in factory-test mode until the reboot (pair query: $r)" ;; *) ck 1 "pair query after nonsig off" "$r" ;; esac

echo "== 4. the reboot that ends the factory session =="
ok reboot; ck $? "reboot → $FT_OUT"
echo "the glasses restart together with the companion: run bt-ft-check.sh without arguments once it is back"

echo "=== $pass passed, $fail failed ==="; [ "$fail" = 0 ]
