#!/bin/sh
# name-check.sh — the device name (sys.name / sys.name.set): the hostname and
# the mDNS instance name follow it, the custom one persists in
# /etc/regoggles/device.name and "" goes back to the default
# (reGoggles-<first 8 of the serial>). Runs on the glasses as root; nothing
# drops on any link:
#
#   sh /tmp/name-check.sh
#
# The mDNS side is seen from a second machine: the instance announced is
# <name>._regoggles._tcp.local (the responder re-announces every 15 s and
# answers a query at once). PASS/FAIL lines; exit 1 when any check failed.
# Leaves the name as it found it.
pass=0; fail=0
ck() { if [ "$1" = 0 ]; then pass=$((pass + 1)); echo "PASS: $2"; else fail=$((fail + 1)); echo "FAIL: $2${3:+ — $3}"; fi; }
q() { ubus call regoggles.system sys.name '{}' 2>/dev/null | tr -d '\n\t '; }
name() { q | sed -n 's/.*"name":"\([^"]*\)".*/\1/p'; }
custom() { q | sed -n 's/.*"custom":true.*/yes/p;s/.*"custom":false.*/no/p'; }
hostname_now() { cat /proc/sys/kernel/hostname; }
set_name() { ubus call regoggles.system sys.name.set "$1" 2>&1 | tr -d '\n\t '; }
orig=$(name); orig_custom=$(custom)
[ -n "$orig" ]; ck $? "sys.name answers: $orig (custom: $orig_custom)"
[ "$(hostname_now)" = "$orig" ]; ck $? "the hostname in force is the device name ($(hostname_now))"

set_name '{"name":"bench-goggles-1"}' | grep -q '"name":"bench-goggles-1"'; ck $? "sys.name.set bench-goggles-1 accepted"
[ "$(name)" = bench-goggles-1 ] && [ "$(custom)" = yes ]; ck $? "sys.name reports the new name as custom"
[ "$(hostname_now)" = bench-goggles-1 ]; ck $? "the hostname changed at once"
[ "$(head -1 /etc/regoggles/device.name 2>/dev/null)" = bench-goggles-1 ]; ck $? "/etc/regoggles/device.name holds it"
set_name '{"name":"bench-goggles-1"}' | grep -q '"changed":false'; ck $? "setting the name already in force: changed false"

for bad in '{"name":"has space"}' '{"name":"-lead"}' '{"name":"trail-"}' \
	   '{"name":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"}' \
	   '{"name":"眼镜"}' '{"name":5}' '{}'; do
	set_name "$bad" >/dev/null
	[ "$(name)" = bench-goggles-1 ]; ck $? "sys.name.set rejects $bad"
done

set_name '{"name":""}' | grep -q '"custom":false'; ck $? "sys.name.set \"\" accepted (back to the default)"
def=$(name)
serial8=$(ubus call regoggles.system sys.info '{}' 2>/dev/null | sed -n 's/.*"serial": "\([^"]*\)".*/\1/p' | cut -c1-8)
[ "$def" = "reGoggles-$serial8" ] && [ "$(custom)" = no ]; ck $? "the default name is reGoggles-$serial8 (got $def)"
[ "$(hostname_now)" = "$def" ]; ck $? "the hostname follows the default"
[ ! -f /etc/regoggles/device.name ]; ck $? "the default leaves no device.name file"

if [ "$orig_custom" = yes ]; then
	set_name "{\"name\":\"$orig\"}" >/dev/null
	[ "$(name)" = "$orig" ] && [ "$(custom)" = yes ]; ck $? "the original custom name $orig restored"
fi
echo "==== $pass passed, $fail failed ===="
[ "$fail" = 0 ]
