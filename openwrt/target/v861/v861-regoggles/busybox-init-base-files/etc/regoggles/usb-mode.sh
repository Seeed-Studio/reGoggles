#!/bin/sh
# USB gadget: a CDC NCM network with adb next to it, adb optional.
#   usb0 is 192.168.9.1 (the hotspot's address), the USB host gets 192.168.9.2
#        from udhcpd; both come from /etc/regoggles/usb-net.conf (IP=,
#        HOST_IP=; sys.usb.mode changes them)
#   adb  FunctionFS next to the network (the controller's ep3 is an interrupt
#        endpoint on this SoC: patches/bsp/0032, 0033). adb is linked first:
#        the gadget core lets a bulk endpoint serve an interrupt descriptor,
#        so NCM bound first would take the bulk IN adb needs.
# adb is off while the marker /etc/regoggles/usb-noadb exists (sys.usb.mode
# {adb:false}); a factory reset removes it and adb is back on.
# Called at boot (S15usbnet) and by regoggles.system sys.usb.mode.
MARK=/etc/regoggles/usb-noadb
# one run at a time: two address changes a second apart would otherwise race
# on the configfs gadget and the second would die with "Resource busy",
# leaving usb0 on the old address (bench 2026-12-09). A queued run reads the
# file after the lock, so it applies the latest pair.
exec 9>/tmp/usb-mode.lock
n=0
until flock -n 9 2>/dev/null; do          # busybox flock has no timeout
	n=$((n + 1))
	[ $n -lt 50 ] || { echo "usb-mode: another run still holds the lock" >&2; exit 1; }
	usleep 200000
done
IP=192.168.9.1
HOST_IP=192.168.9.2
# absent file = the defaults (a fresh unit has none; sourcing a missing file
# ends a non-interactive shell)
[ -f /etc/regoggles/usb-net.conf ] && . /etc/regoggles/usb-net.conf
G=/sys/kernel/config/usb_gadget/g1
UDC=$(ls /sys/class/udc 2>/dev/null | head -1)
ADB=1; [ -e "$MARK" ] && ADB=0
udhcpd_usb_stop() { [ -f /tmp/udhcpd-usb.pid ] && kill "$(cat /tmp/udhcpd-usb.pid)" 2>/dev/null; }

# stable per-unit MACs: the host names its interface after the host MAC, and
# two glasses on one host must not share one (five bytes of the SoC serial)
S=$(sed -n 's/^.*sunxi_serial[ :]*//p' /sys/class/sunxi_info/sys_info 2>/dev/null | head -1)
S=$(echo "$S" | tr -cd '0-9a-fA-F' | cut -c1-10)
[ ${#S} -eq 10 ] || S=0200865001
D="02:$(echo "$S" | sed 's/\(..\)\(..\)\(..\)\(..\)\(..\)/\1:\2:\3:\4:\5/')"
N=$(( 0x$(echo "$S" | cut -c9-10) )); [ $N -lt 255 ] || N=0
H="${D%??}$(printf '%02X' $((N + 1)))"

# the gadget is built here rather than with setusbconfig: the NCM MACs are
# writable only on a function instance that has never been linked, and
# setusbconfig adb would drop the network
[ -d /sys/kernel/config/usb_gadget ] || mount -t configfs none /sys/kernel/config
[ -n "$UDC" ] || { echo "usb-mode: no UDC" >&2; exit 1; }
killall -9 adbd 2>/dev/null
udhcpd_usb_stop
ifconfig usb0 down 2>/dev/null          # the UDC refuses to unbind a live NCM link
[ -e $G/UDC ] && echo "" > $G/UDC       # nothing bound yet on a fresh boot
rm -f $G/configs/c.1/ffs.adb $G/configs/c.1/ncm.usb0 $G/configs/c.1/f1 \
      $G/configs/c.1/rndis.usb0 $G/configs/c.1/acm.usb0 $G/configs/c.1/ecm.usb0 \
      $G/configs/c.1/mass_storage.usb0 $G/configs/c.1/uvc.usb0
rmdir $G/functions/ncm.usb0 2>/dev/null
mkdir -p $G/strings/0x409 $G/configs/c.1 $G/functions/ncm.usb0
echo "$H" > $G/functions/ncm.usb0/host_addr
echo "$D" > $G/functions/ncm.usb0/dev_addr
echo "reGoggles" > $G/strings/0x409/manufacturer
echo "$S" > $G/strings/0x409/serialnumber
if [ $ADB = 1 ]; then
	# the identity the vendor's adb gadget has always had: hosts whose adb
	# or USB driver picks devices by vendor find it; NCM binds by class
	echo 0x18d1 > $G/idVendor
	echo 0xd002 > $G/idProduct
	echo "reGoggles USB network (NCM) + adb" > $G/strings/0x409/product
	echo 0xef > $G/bDeviceClass
	echo 0x02 > $G/bDeviceSubClass
	echo 0x01 > $G/bDeviceProtocol
	mkdir -p $G/functions/ffs.adb /dev/usb-ffs/adb
	grep -q " /dev/usb-ffs/adb " /proc/mounts 2>/dev/null || \
		mount -o uid=2000,gid=2000 -t functionfs adb /dev/usb-ffs/adb/
	ln -s $G/functions/ffs.adb/ $G/configs/c.1/ffs.adb
	# adbd writes its descriptors, then binds the gadget (writes UDC) itself;
	# /etc/init.d/adbd is not used: it would call setusbconfig adb
	( trap "" HUP; exec /bin/adbd -D ) >/dev/null 2>&1 </dev/null 9>&- &
fi
ln -s $G/functions/ncm.usb0/ $G/configs/c.1/ncm.usb0
if [ $ADB = 1 ]; then
	# the bind waits for adbd's descriptors; if adbd did not bind, do it here
	n=0
	while [ $n -lt 10 ] && ! cat $G/UDC 2>/dev/null | grep -q .; do usleep 200000; n=$((n + 1)); done
	n=0
	while [ $n -lt 10 ] && ! cat $G/UDC 2>/dev/null | grep -q .; do
		echo "$UDC" > $G/UDC 2>/dev/null
		usleep 500000; n=$((n + 1))
	done
else
	echo 0x0525 > $G/idVendor
	echo 0xa4a1 > $G/idProduct
	echo "reGoggles USB network (NCM)" > $G/strings/0x409/product
	echo 0x00 > $G/bDeviceClass
	echo 0x00 > $G/bDeviceSubClass
	echo 0x00 > $G/bDeviceProtocol
	echo "$UDC" > $G/UDC
fi
sleep 2

# /32 on purpose: a /24 here would compete with the hotspot's for the replies
ifconfig usb0 $IP netmask 255.255.255.255 up
route del -host 192.168.9.2 dev usb0 2>/dev/null
route add -host $HOST_IP dev usb0 2>/dev/null
udhcpd_usb_stop
cat > /tmp/udhcpd-usb.conf <<CONF
start $HOST_IP
end $HOST_IP
interface usb0
opt subnet 255.255.255.0
opt router $IP
opt dns $IP
opt lease 86400
lease_file /tmp/udhcpd-usb.leases
pidfile /tmp/udhcpd-usb.pid
CONF
: > /tmp/udhcpd-usb.leases
# 9>&-: a daemon that inherits the lock's descriptor would hold the lock
# for as long as it lives
udhcpd /tmp/udhcpd-usb.conf 9>&-
