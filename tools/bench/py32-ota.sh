#!/bin/sh
# py32-ota.sh — status and upgrade of the PY32 camera-2 bridge, through the
# kernel driver's sysfs (bsp/drivers/misc/py32-i2c-bridge). Runs on the V881.
#
#   py32-ota.sh status
#   py32-ota.sh install FILE.img | FILE-dual.bin [--slot a|b] [--no-confirm]
#   py32-ota.sh stay | abort | confirm | rollback | reset
#
# The driver owns the mailbox: it serializes every access with the camera's
# own traffic and keeps the bus quiet while the MCU works on flash.
# Image layout: mcu/py32-i2c-proxy/src/py32_proto.h (tools/mkimage.py).
SYS=/sys/bus/i2c/devices/1-0011
HDR=256
PAGE=128

# one key of a "k=v k=v" sysfs line
val() { tr ' ' '\n' < "$SYS/$2" 2>/dev/null | sed -n "s/^$1=//p" | head -1; }

# little-endian u32 at an offset; busybox hexdump prints each byte pair as
# "001c" for bytes 1c 00, i.e. high byte first
u32() {
    set -- $(hexdump -v -n 4 -s $2 "$1")
    echo $(( 0x${2:2:2} + 0x${2:0:2} * 256 + 0x${3:2:2} * 65536 + 0x${3:0:2} * 16777216 ))
}

py32_wait() {   # $1 = what (app|boot)  $2 = timeout (x 100 ms)
    n=$2
    while [ "$n" -gt 0 ]; do
        v=$(val version fw_state 2>/dev/null)
        case "$1:$v" in
            app:0x1[0-9a-f]) ;;
            boot:0x10) return 0 ;;
            app:0x*) return 0 ;;
        esac
        n=$((n - 1)); usleep 100000
    done
    echo "py32-ota: timed out waiting for $1" >&2
    return 1
}

py32_install() {
    img=$1; want=$2; confirm=1
    [ "$3" = "--no-confirm" ] && confirm=0
    [ -f "$img" ] || { echo "py32-ota: no such file: $img" >&2; return 1; }
    # a dual image: pick the half for the slot being written
    if [ "$(u32 "$img" 0)" = 1348023108 ]; then     # PY32_CT_MAGIC
        ver=$(val version fw_state); [ "$ver" = "0x10" ] || echo stay > "$SYS/ctl"
        py32_wait boot 50 || return 1
        [ -n "$want" ] || want=$( [ "$(val active fw_state)" = A ] && echo b || echo a )
        off=$(u32 "$img" $([ "$want" = a ] && echo 12 || echo 20))
        size=$(u32 "$img" $([ "$want" = a ] && echo 16 || echo 24))
        tmp=/tmp/py32-ota-slot.img
        tail -c +$((off + 1)) "$img" | head -c $size > "$tmp"
        img=$tmp; off=0
    fi
    size=$(wc -c < "$img")
    ver=$(val version fw_state); [ "$ver" = "0x10" ] || echo stay > "$SYS/ctl"
    py32_wait boot 50 || return 1
    [ -n "$want" ] || want=$( [ "$(val active fw_state)" = A ] && echo b || echo a )
    # the image must be linked for the slot being written
    base=$(( $([ "$want" = a ] && echo 0x08002100 || echo 0x08008100) ))   # PY32_SLOT_x_BASE + PY32_HDR_SIZE
    link=$(u32 "$img" 12)
    [ "$link" = "$base" ] || { echo "py32-ota: image is linked for the other slot" >&2; return 1; }
    crc=$(u32 "$img" 20)
    tf=$(val tflash ota_status); te=$(val terase ota_status)
    t0=$(cut -d. -f1 /proc/uptime)
    echo "begin $size $crc" > "$SYS/ota_cmd" || return 1
    n=100
    while :; do
        st=$(val state ota_status 2>/dev/null)
        case "$st" in 2) break ;; 5) echo "py32-ota: begin failed: error $(val error ota_status)" >&2; return 1 ;; esac
        n=$((n - 1)); [ "$n" -gt 0 ] || { echo "py32-ota: erase timed out (state ${st:-unreadable})" >&2; return 1; }
        usleep "$((te * 1000))"
    done
    pages=$(( (size + PAGE - 1) / PAGE ))
    i=0
    while [ "$i" -lt "$pages" ]; do
        dd if="$img" bs=$PAGE skip=$i count=1 2>/dev/null > "$SYS/ota_data" || { echo "py32-ota: data write failed at page $i" >&2; return 1; }
        echo flash > "$SYS/ota_cmd" || { echo "py32-ota: flash failed at page $i" >&2; return 1; }
        i=$((i + 1))
    done
    echo finalize > "$SYS/ota_cmd" || return 1
    n=50
    while :; do
        st=$(val state ota_status 2>/dev/null)
        case "$st" in 4) break ;; 5) echo "py32-ota: rejected: error $(val error ota_status)" >&2; echo abort > "$SYS/ota_cmd"; return 1 ;; esac
        n=$((n - 1)); [ "$n" -gt 0 ] || { echo "py32-ota: verify timed out (state ${st:-unreadable})" >&2; return 1; }
        usleep 20000
    done
    echo activate > "$SYS/ota_cmd"
    py32_wait app 100 || return 1
    st=$(cat "$SYS/fw_state")
    echo "py32-ota: $(echo "$st" | sed 's/ build=[0-9a-f]*//')  ($(( $(cut -d. -f1 /proc/uptime) - t0 )) s)"
    case "$st" in *trial=1*) [ "$confirm" = 1 ] && echo confirm > "$SYS/ctl" ;; esac
    return 0
}

case "$1" in
    status)
        echo "$(cat "$SYS/fw_state")"
        if [ "$(val boot fw_state)" = 1 ]; then
            echo "upgrade: $(cat "$SYS/ota_status")"
        else
            echo "mcu:     $(cat "$SYS/diag")"
        fi
        echo "kernel:  $(cat "$SYS/stats")" ;;
    install) shift; py32_install "$@" ;;
    stay)     echo stay > "$SYS/ctl"; py32_wait boot 50 && cat "$SYS/fw_state" ;;
    abort)    echo abort > "$SYS/ota_cmd"; py32_wait app 50 && cat "$SYS/fw_state" ;;
    confirm)  echo confirm > "$SYS/ctl"; usleep 300000; cat "$SYS/fw_state" ;;
    rollback) echo rollback > "$SYS/ctl"; py32_wait app 50 && cat "$SYS/fw_state" ;;
    reset)    echo reset > "$SYS/ctl"; py32_wait app 50 && cat "$SYS/fw_state" ;;
    *) sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'; exit 1 ;;
esac
