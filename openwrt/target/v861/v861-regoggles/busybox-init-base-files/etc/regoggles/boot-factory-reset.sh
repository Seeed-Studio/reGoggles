#!/bin/sh
# Hardware factory reset watcher: launched right after wq7036.ko loads and runs
# continuously. Holding Vol+ (bit 1) + Vol- (bit 2) continuously for 8 s at any
# time triggers a full factory reset (2 s = alternating LED feedback, release
# cancels; 8 s = 6x sync fast-blink, wipe user data/config/overlay, reboot).
trap "" HUP

DRY=0
[ "$1" = "--dry-run" ] && DRY=1

DEV=""
for _w in $(seq 1 20); do
	for d in /sys/bus/serial/drivers/wq7036/*; do
		if [ -r "$d/keys_down" ]; then
			DEV="$d"
			break 2
		fi
	done
	usleep 100000
done
[ -n "$DEV" ] || exit 0

GLED=/sys/class/leds/regoggles:green/brightness
WLED=/sys/class/leds/wq:white/brightness
led_set() {
	[ -w "$1" ] && echo "$2" > "$1" 2>/dev/null
}
restore_leds() {
	led_set "$GLED" 0
	led_set "$WLED" 0
	if command -v ubus >/dev/null 2>&1; then
		( ubus call regoggles.system sys.led.set '{"name":"regoggles:green","state":"auto"}' >/dev/null 2>&1
		  ubus call regoggles.system sys.led.set '{"name":"wq:white","state":"auto"}' >/dev/null 2>&1 ) &
	fi
}

held=0
combo_fb=0
while true; do
	if ! read raw < "$DEV/keys_down" 2>/dev/null; then
		raw=0
	fi
	mask=$((raw))
	if [ $((mask & 6)) -eq 6 ]; then
		held=$((held + 1))
		if [ $held -eq 10 ]; then
			combo_fb=1
			if [ -f /tmp/boot-led.pid ]; then
				kill "$(cat /tmp/boot-led.pid)" 2>/dev/null
				rm -f /tmp/boot-led.pid
			fi
		fi
		if [ $combo_fb -eq 1 ]; then
			if [ $((held % 2)) -eq 0 ]; then
				led_set "$GLED" 255
				led_set "$WLED" 0
			else
				led_set "$GLED" 0
				led_set "$WLED" 100
			fi
		fi
		if [ $held -ge 40 ]; then
			echo "[factory-reset] Vol+ + Vol- held 8s — resetting" > /dev/kmsg 2>/dev/null
			if [ $DRY -eq 0 ]; then
				killall -q regoggles-sysd regoggles-camerad media-pipeline regoggles-audiod 2>/dev/null
			fi
			i=0
			while [ $i -lt 6 ]; do
				led_set "$GLED" 255
				led_set "$WLED" 100
				usleep 120000
				led_set "$GLED" 0
				led_set "$WLED" 0
				usleep 120000
				i=$((i + 1))
			done
			if [ $DRY -eq 1 ]; then
				restore_leds
				exit 0
			fi
			rm -rf /mnt/UDISK/recordings /mnt/UDISK/audio \
			       /mnt/UDISK/regoggles-upload-*.swu \
			       /mnt/UDISK/media-pipeline.log /mnt/UDISK/boot-dmesg.txt \
			       /mnt/UDISK/jpegtest.jpg* \
			       /mnt/UDISK/regoggles-wifi.conf /mnt/UDISK/.password-set \
			       /mnt/UDISK/regoggles-clock /mnt/UDISK/regoggles-boots.log \
			       /mnt/UDISK/regoggles-crash.log /mnt/UDISK/regoggles-thermal.log \
			       /mnt/UDISK/regoggles-wqota \
			       /etc/regoggles/devices.conf /etc/regoggles/ssh.off \
			       /etc/regoggles/wifi.off \
			       /etc/regoggles/usb-noadb /etc/regoggles/usb-net.conf \
			       /etc/regoggles/device.name \
			       /etc/regoggles/stream.conf \
			       /etc/regoggles/led.conf /etc/regoggles/camera-led.conf \
			       /etc/regoggles/thermal.conf /etc/regoggles/audio.conf \
			       /etc/dropbear/authorized_keys /etc/regogglesd/ptokens \
			       /etc/regoggles/wifi.conf /calib/wifi.conf
			if [ -f /etc/regoggles/default-shadow ]; then
				cp /etc/regoggles/default-shadow /etc/shadow
				chmod 600 /etc/shadow
			fi
			if [ -w /dev/wq_ctl ]; then
				# BT_CTL RESET_NAME (del RG_KV_BT_LOCAL_NAME)
				printf '\023\006\000' > /dev/wq_ctl 2>/dev/null
				# AUDIO_ALGO_PARAM_SET PRESET=0xFF (del RG_KV_ENC_REC_CFG)
				printf '\020\000\000\377\000' > /dev/wq_ctl 2>/dev/null
				# BT_CTL ADV_SET=1 (restore BLE advertising)
				printf '\023\001\001\001' > /dev/wq_ctl 2>/dev/null
			fi
			[ -w "$DEV/bt_pair_window" ] && echo clear > "$DEV/bt_pair_window" 2>/dev/null
			fw_setenv parts_clean rootfs_data 2>/dev/null
			mkdir -p /mnt/UDISK/recordings /mnt/UDISK/audio
			sync
			# Wait for WQ 500 ms deferred bond clear to flush to flash before cold reset
			sleep 2
			if [ -w "$DEV/wq_reset" ] && echo 1 > "$DEV/wq_reset" 2>/dev/null; then
				sleep 2
			fi
			/sbin/reboot
			exit 0
		fi
		usleep 200000
	else
		if [ $combo_fb -eq 1 ]; then
			restore_leds
			combo_fb=0
		fi
		held=0
		usleep 500000
	fi
done
