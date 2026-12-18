#!/bin/sh
# stall-probe.sh [seconds=12] — how long the whole board stood still around a
# camera start: samples /proc/uptime about every 100 ms while nothing,
# a dual stream and a cold dual recording start, and prints the longest gaps
# between two samples. Run as root on the glasses (ubus).
SECS=${1:-12}
LOG=/tmp/stall-probe.log
DIR=/mnt/UDISK/recordings/stall-probe

sample() {
	END=$(( $(cut -d. -f1 /proc/uptime) + SECS ))
	while [ "$(cut -d. -f1 /proc/uptime)" -lt "$END" ]; do
		echo "$(cut -d' ' -f1 /proc/uptime) $(awk '/MemAvailable/ {print $2}' /proc/meminfo)" >> $LOG
	done
}

report() {
	awk -v label="$1" '
		NR > 1 { gap = $1 - prev; if (gap > longest) longest = gap; if (gap > 0.2) big++ }
		{ prev = $1; if (!minm || $2 < minm) minm = $2 }
		END { printf "%-22s samples %d, longest gap %.3f s, gaps over 200 ms: %d, lowest MemAvailable %d kB\n", label, NR, longest, big, minm }' $LOG
}

probe() {
	: > $LOG
	sample &
	sp=$!
	sleep 1
	ubus call regoggles.camera "$1" "$2" > /dev/null 2>&1
	wait $sp
	report "$3"
}

mkdir -p $DIR
probe camera.status '{}' "idle (control)"
probe camera.stream.start '{"cams":[0,1]}' "dual stream start"
ubus call regoggles.camera camera.stream.stop '{}' > /dev/null 2>&1
sleep 3
probe camera.record.start "{\"cams\":[0,1],\"dir\":\"$DIR\",\"audio\":\"mp4\",\"segment_s\":0}" "record 1 (fresh)"
sleep 2
ubus call regoggles.camera camera.record.stop '{}' > /dev/null 2>&1
sleep 3
probe camera.record.start "{\"cams\":[0,1],\"dir\":\"$DIR\",\"audio\":\"mp4\",\"segment_s\":0}" "record 2 (again)"
sleep 2
ubus call regoggles.camera camera.record.stop '{}' > /dev/null 2>&1
rm -rf $DIR $LOG
