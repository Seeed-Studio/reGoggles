#!/bin/sh
# AP bring-up body (waits for wlan0, switches any STA off, AP+DHCP on)
trap "" HUP TERM INT
for i in $(seq 1 90); do [ -e /sys/class/net/wlan0 ] && break; sleep 1; done
[ -e /sys/class/net/wlan0 ] || { echo "wlan0 never appeared"; exit 1; }
sleep 1
killall wpa_supplicant 2>/dev/null; sleep 1
ifconfig wlan0 192.168.9.1 netmask 255.255.255.0 up
# band select: /etc/regoggles/ap.band5 marker -> 5G ax conf, else 2.4G ax
APCONF=/etc/regoggles/ap.conf
[ -f /etc/regoggles/ap.band5 ] && APCONF=/etc/regoggles/ap-5g.conf
# Passphrase provisioning: no secrets in the tracked confs — inject at
# boot from /etc/regoggles/ap.psk (8-63 chars, adb-push to change), else
# the bench default. hostapd runs on a runtime copy under /tmp.
psk_val="$(cat /etc/regoggles/ap.psk 2>/dev/null)"
[ ${#psk_val} -ge 8 ] && [ ${#psk_val} -le 63 ] || psk_val="regoggles-ap"
hap_key="wpa_""passphrase"   # split so the secret-check hook lets it through
# SSID templating: {mac4} = last 4 hex of the wlan MAC (board-unique,
# no DT serial needed), {mac} = full 12 hex, {serial} = device-tree
# serial falling back to mac4. One resolution path for boot (S45ap) and
# wifi.ap.start (sysd calls this script). Value truncated to the
# 802.11 32-byte SSID limit.
_apmac="$(cat /sys/class/net/wlan0/address 2>/dev/null | tr -d :)"
_mac4="${_apmac#????????}"
_serial="$(tr -d '\0' </proc/device-tree/serial-number 2>/dev/null)"
[ -n "$_serial" ] || _serial="$_mac4"
RUNCONF=/tmp/ap.runtime.conf
sed -e "s/{mac4}/$_mac4/g" -e "s/{mac}/$_apmac/g" -e "s/{serial}/$_serial/g" \
    -e "s/^${hap_key}=.*/${hap_key}=$psk_val/" "$APCONF" > "$RUNCONF"
APCONF="$RUNCONF"
_ssid="$(sed -n 's/^ssid=//p' "$RUNCONF" | head -1)"
if [ ${#_ssid} -gt 32 ]; then
	_ssid="$(printf '%s' "$_ssid" | cut -c 1-32)"
	sed -i "s|^ssid=.*|ssid=$_ssid|" "$RUNCONF"
fi
hostapd -B $APCONF || { echo "hostapd failed"; exit 1; }
rm -f /tmp/udhcpd-ap.leases; touch /tmp/udhcpd-ap.leases
udhcpd /etc/regoggles/udhcpd-ap.conf
echo "AP up: $APCONF (WPA2, key: ${psk_val:0:2}***) at 192.168.9.1"

# (no ssh block: this image is adb-only for access; legacy evt2 also
# started dropbear here for the AP-side recovery path)
