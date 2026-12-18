#!/usr/bin/env bash
# sim-peers.sh — LAN peer simulator bench tool. RUN ON THE JUMP HOST ONLY
# (Linux, sudo, iproute2, python3). Never run this on the board.
#
# Fakes two reGoggles devices for the console peers card: adds two /24 IP
# aliases to a LAN interface and runs one legacy mDNS responder per alias.
#
#   instance reGoggles-sim-a  host sim-a.local  A BASE_IP    SRV port 8080
#   instance reGoggles-sim-b  host sim-b.local  A BASE_IP+1  SRV port 8080
#
# Discovery only — nothing listens on port 8080, so connecting to a simulated
# peer will fail. See tools/bench/README.md for protocol details and limits.
#
# Usage:
#   sim-peers.sh start [IFACE] [BASE_IP]   # defaults: eth0 192.168.9.201
#   sim-peers.sh stop  [IFACE] [BASE_IP]   # args optional; state file wins
#   sim-peers.sh status                    # pid liveness + alias addresses
#
# Deliver both files from the repo to the jump host (fill in placeholders;
# the target dir already holds the legacy regoggles-mdns responder):
#   scp tools/bench/sim-peers.sh tools/bench/mdns-sim-responder.py \
#       <jump-user>@<jump-host>:rg-bench/tools/
#
# Responder selection: $RESPONDER env override if set, else
# ~/rg-bench/tools/regoggles-mdns, else mdns-sim-responder.py sitting
# next to this script.
#
# State: /tmp/sim-peers.pids — "# iface=..." / "# base=..." metadata lines
#        followed by one responder pid per line.
# Logs:  /tmp/sim-a.log, /tmp/sim-b.log (appended; responder startup banner
#        lands there even without -v).
# stop:  SIGTERM the pids (responder answers with an mDNS goodbye, TTL 0),
#        then sudo ip addr del both aliases (errors ignored).

set -u

PIDFILE=/tmp/sim-peers.pids
DEFAULT_IFACE=eth0
DEFAULT_BASE=192.168.9.201

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

die() { echo "sim-peers: $*" >&2; exit 1; }

valid_ip() {
    local ip="$1" o
    [[ "$ip" =~ ^([0-9]{1,3}\.){3}[0-9]{1,3}$ ]] || return 1
    local IFS=.
    for o in $ip; do
        [ "$o" -le 255 ] || return 1
    done
    return 0
}

ip_next() { # BASE_IP + 1 as a 32-bit increment (handles octet carry)
    local IFS=.
    read -r a b c d <<< "$1"
    local n=$(( (10#$a << 24) | (10#$b << 16) | (10#$c << 8) | 10#$d ))
    n=$((n + 1))
    printf '%d.%d.%d.%d\n' \
        $(( (n >> 24) & 255 )) $(( (n >> 16) & 255 )) \
        $(( (n >> 8) & 255 )) $(( n & 255 ))
}

pick_responder() {
    if [ -n "${RESPONDER:-}" ]; then
        [ -f "$RESPONDER" ] || die "RESPONDER=$RESPONDER not found"
    elif [ -f "$HOME/rg-bench/tools/regoggles-mdns" ]; then
        RESPONDER="$HOME/rg-bench/tools/regoggles-mdns"
    else
        RESPONDER="$SCRIPT_DIR/mdns-sim-responder.py"
    fi
    [ -f "$RESPONDER" ] || die "no responder found; set RESPONDER or keep mdns-sim-responder.py next to this script"
}

state_get() { # metadata value from the pidfile ("iface" / "base"), empty if absent
    sed -n "s/^# $1=//p" "$PIDFILE" 2>/dev/null | head -n1
}

state_pids() {
    grep -E '^[0-9]+$' "$PIDFILE" 2>/dev/null || true
}

cmd_start() {
    local iface="${1:-$DEFAULT_IFACE}" base="${2:-$DEFAULT_BASE}"
    valid_ip "$base" || die "bad BASE_IP: $base"
    local ip2
    ip2="$(ip_next "$base")"
    command -v python3 >/dev/null 2>&1 || die "python3 not found"
    pick_responder

    local p
    for p in $(state_pids); do
        if kill -0 "$p" 2>/dev/null; then
            die "already running (pid $p alive); run stop first"
        fi
    done

    # Add the aliases; tolerate EEXIST, fail on anything else (e.g. bad iface).
    sudo ip addr add "$base/24" dev "$iface" 2>/dev/null \
        || ip -o addr show dev "$iface" 2>/dev/null | grep -q "inet $base/" \
        || die "cannot add $base/24 on $iface"
    sudo ip addr add "$ip2/24" dev "$iface" 2>/dev/null \
        || ip -o addr show dev "$iface" 2>/dev/null | grep -q "inet $ip2/" \
        || die "cannot add $ip2/24 on $iface"

    {
        echo "# iface=$iface"
        echo "# base=$base"
    } > "$PIDFILE"

    # SIGHUP-safe detach: the subshell ignores HUP, exec keeps the pid, and
    # the responder itself also ignores HUP / answers TERM with a goodbye.
    ( trap "" HUP; exec python3 "$RESPONDER" --instance reGoggles-sim-a \
        --label sim-a --ips "$base" --port 8080 >>/tmp/sim-a.log 2>&1 ) &
    echo $! >> "$PIDFILE"
    ( trap "" HUP; exec python3 "$RESPONDER" --instance reGoggles-sim-b \
        --label sim-b --ips "$ip2" --port 8080 >>/tmp/sim-b.log 2>&1 ) &
    echo $! >> "$PIDFILE"

    echo "sim-peers: started on $iface ($base, $ip2) responder=$RESPONDER"
    echo "sim-peers: pids in $PIDFILE; logs /tmp/sim-a.log /tmp/sim-b.log"
}

cmd_stop() {
    local iface base
    iface="$(state_get iface)"
    base="$(state_get base)"
    iface="${1:-${iface:-$DEFAULT_IFACE}}"
    base="${2:-${base:-$DEFAULT_BASE}}"
    valid_ip "$base" || die "bad BASE_IP: $base"
    local ip2
    ip2="$(ip_next "$base")"

    local p i
    for p in $(state_pids); do
        if kill -0 "$p" 2>/dev/null; then
            kill "$p" 2>/dev/null || true
            # give the responder up to 2 s to send its goodbye and exit
            for i in 1 2 3 4 5 6 7 8 9 10; do
                kill -0 "$p" 2>/dev/null || break
                sleep 0.2
            done
            echo "sim-peers: killed pid $p"
        fi
    done
    sudo ip addr del "$base/24" dev "$iface" 2>/dev/null || true
    sudo ip addr del "$ip2/24" dev "$iface" 2>/dev/null || true
    rm -f "$PIDFILE"
    echo "sim-peers: stopped (aliases $base, $ip2 removed from $iface)"
}

cmd_status() {
    local iface base
    iface="$(state_get iface)"
    base="$(state_get base)"
    iface="${1:-${iface:-$DEFAULT_IFACE}}"
    base="${2:-${base:-$DEFAULT_BASE}}"
    valid_ip "$base" || die "bad BASE_IP: $base"
    local ip2
    ip2="$(ip_next "$base")"

    echo "sim-peers: iface=$iface base=$base next=$ip2 pidfile=$PIDFILE"
    local p found=0
    for p in $(state_pids); do
        found=1
        if kill -0 "$p" 2>/dev/null; then
            echo "pid $p: alive  $(ps -o args= -p "$p" 2>/dev/null)"
        else
            echo "pid $p: dead (check /tmp/sim-a.log /tmp/sim-b.log)"
        fi
    done
    [ "$found" = 1 ] || echo "no pids recorded (not started?)"
    echo "--- $iface sim aliases ---"
    ip addr show dev "$iface" 2>/dev/null \
        | grep -e "inet $base/" -e "inet $ip2/" \
        || echo "(no sim aliases present)"
}

cmd="${1:-}"
shift || true
case "$cmd" in
    start)  cmd_start "$@" ;;
    stop)   cmd_stop "$@" ;;
    status) cmd_status "$@" ;;
    *)
        echo "usage: $0 {start|stop|status} [IFACE] [BASE_IP]" >&2
        echo "       defaults: IFACE=$DEFAULT_IFACE BASE_IP=$DEFAULT_BASE" >&2
        exit 2
        ;;
esac
