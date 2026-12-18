#!/usr/bin/env python3
"""regoggles-mdns — device discovery responder (mDNS + DNS-SD, RFC 6762/6763).

Announces the glasses on every IPv4 link so clients find them without any
configured address:

  host name    <label>.local                          A     one per interface IP
  service type _regoggles._tcp.local                  PTR   -> service instance
  instance     reGoggles-<serial>._regoggles._tcp     SRV   port + target host
                                                      TXT   model/serial/fw/slot

<label> derives from the board serial (/proc/device-tree/serial-number):
deterministic, unique per device, stable across reboots. Deterministic names
are why this responder intentionally does NOT implement RFC 6762 sec. 8.1
probing/conflict arbitration — the one line that separates it from avahi.
Fallback label "regoggles" covers boards without a SID (single-device bench).

Identity for the TXT record comes from the same files sysd reads
(/etc/regoggles_version, fw_printenv boot_partition) — NOT via ubus, so the
device stays discoverable even when reGogglesd is down.

Runs on python3-light: stdlib socket/struct/select/signal/sys/time/subprocess
only. Also deliberately not implemented (see the discovery contract in
docs/api/objects/discovery.md):
known-answer suppression, _http._tcp aliasing, service subtype enumeration.

Usage: regoggles-mdns [--label NAME] [--instance NAME] [--port N]
                      [--ips A,B,...] [--bind-port N] [--no-announce] [-v]
"""
import select
import signal
import socket
import struct
import subprocess
import sys
import time

GROUP = "224.0.0.251"
MDNS_PORT = 5353
TYPE_A, TYPE_PTR, TYPE_TXT, TYPE_SRV, TYPE_ANY = 1, 12, 16, 33, 255
TTL_HOST, TTL_SRV_TXT, TTL_PTR, TTL_LEGACY = 120, 120, 4500, 8
SVC = "_regoggles._tcp.local"
META = "_services._dns-sd._udp.local"
REFRESH_SECS = 15.0

VERBOSE = False


def log(msg):
    if VERBOSE:
        sys.stderr.write("regoggles-mdns: %s\n" % msg)
        sys.stderr.flush()


class Stop(Exception):
    pass


# ---------------------------------------------------------------- wire format

def enc_name(name):
    out = b""
    for label in name.rstrip(".").split("."):
        b = label.encode("latin-1")
        if not 0 < len(b) < 64:
            raise ValueError("bad dns label %r" % label)
        out += bytes([len(b)]) + b
    return out + b"\x00"


def parse_name(pkt, off):
    """Return (lowercased name, offset after the name) or (None, None)."""
    labels, jumps, end = [], 0, None
    while True:
        if off >= len(pkt) or jumps > 16:
            return None, None
        l = pkt[off]
        if l == 0:
            if end is None:
                end = off + 1
            break
        if (l & 0xC0) == 0xC0:
            if off + 2 > len(pkt):
                return None, None
            if end is None:
                end = off + 2
            off = ((l & 0x3F) << 8) | pkt[off + 1]
            jumps += 1
            continue
        if l & 0xC0 or off + 1 + l > len(pkt):
            return None, None
        labels.append(pkt[off + 1:off + 1 + l])
        off += 1 + l
    return b".".join(labels).decode("latin-1").lower(), end


def rr(name, rtype, rdata, ttl, flush=False):
    cls = 1 | (0x8000 if flush else 0)
    return enc_name(name) + struct.pack(">HHIH", rtype, cls, ttl,
                                        len(rdata)) + rdata


def txt_rdata(pairs):
    """RFC 6763 sec. 6.1: first string empty (TXT version 1), then key=value."""
    out = b"\x00"
    for kv in pairs:
        b = kv.encode("latin-1")
        if len(b) > 254:
            b = b[:254]
        out += bytes([len(b)]) + b
    return out


# ------------------------------------------------------------------- identity

def read_trim(path, limit=128):
    try:
        with open(path, "rb") as f:
            return f.read(limit).split(b"\x00")[0].decode("latin-1").strip()
    except Exception:
        return ""


def derive_suffix():
    """Device serial -> short unique name suffix (hex tail of the SID)."""
    serial = read_trim("/proc/device-tree/serial-number")
    keep = "".join(c for c in serial.lower() if c.isalnum())
    return serial, (keep[-8:] if len(keep) > 8 else keep)


def read_fw_version():
    for line in read_trim("/etc/regoggles_version", 4096).splitlines():
        if line.startswith("REGOOGLES_VERSION="):
            return line.split("=", 1)[1].strip().strip("'\"")
    return ""


def read_slot():
    try:
        out = subprocess.run(["fw_printenv", "-n", "boot_partition"],
                             capture_output=True, timeout=3)
        v = out.stdout.decode("latin-1", "replace")
    except Exception:
        return ""
    if "bootB" in v:
        return "B"
    if "bootA" in v:
        return "A"
    return ""


# ---------------------------------------------------------------- interfaces

def enum_ips():
    """Non-loopback IPv4 addresses: `ip -o` first, busybox ifconfig fallback."""
    ips = []
    try:
        out = subprocess.run(["ip", "-o", "-4", "addr", "show"],
                             capture_output=True, timeout=3)
        for line in out.stdout.decode("latin-1", "replace").splitlines():
            parts = line.split()
            # "<idx>: <dev> inet <ip>/<prefix> ..."
            if len(parts) >= 4 and parts[2] == "inet" and parts[1] != "lo":
                ips.append(parts[3].split("/")[0])
    except Exception:
        pass
    if not ips:
        try:
            out = subprocess.run(["ifconfig", "-a"], capture_output=True,
                                 timeout=3)
            cur = None
            for line in out.stdout.decode("latin-1", "replace").splitlines():
                if line and not line[0].isspace():
                    cur = line.split()[0].rstrip(":")
                elif "inet addr:" in line and cur and cur != "lo":
                    ips.append(line.split("inet addr:")[1].split()[0])
        except Exception:
            pass
    seen, uniq = set(), []
    for ip in ips:
        if ip not in seen:
            seen.add(ip)
            uniq.append(ip)
    return uniq


# ----------------------------------------------------------------- responder

class Responder:
    def __init__(self, label, instance, port, txt_pairs, bind_port):
        self.host = (label + ".local").lower()
        # comparisons are case-insensitive (queries arrive lowercased)
        self.instance = (instance + "." + SVC).lower()
        self.port = port
        self.txt = txt_pairs
        self.bind_port = bind_port
        self.ips = []
        self.joined = set()

        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        if hasattr(socket, "SO_REUSEPORT"):
            self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
        try:
            self.sock.setsockopt(socket.IPPROTO_IP,
                                 socket.IP_MULTICAST_TTL, 255)
        except OSError:
            pass
        self.sock.bind(("", bind_port))

    # -- record builders (flush bit only on unique records: A/SRV/TXT) --

    def a_records(self, ttl, flush=True):
        return [rr(self.host, TYPE_A, socket.inet_aton(ip), ttl, flush)
                for ip in self.ips]

    def ptr_meta(self, ttl):
        return rr(META, TYPE_PTR, enc_name(SVC), ttl)

    def ptr_service(self, ttl):
        return rr(SVC, TYPE_PTR, enc_name(self.instance), ttl)

    def srv_record(self, ttl, flush=True):
        rdata = struct.pack(">HHH", 0, 0, self.port) + enc_name(self.host)
        return rr(self.instance, TYPE_SRV, rdata, ttl, flush)

    def txt_record(self, ttl, flush=True):
        return rr(self.instance, TYPE_TXT, txt_rdata(self.txt), ttl, flush)

    def service_records(self, ttl):
        """Everything except the host A records."""
        return [self.ptr_meta(ttl), self.ptr_service(ttl),
                self.srv_record(ttl), self.txt_record(ttl)]

    # -- socket plumbing --

    def rejoin_groups(self):
        for ip in self.ips:
            if ip in self.joined or ip.startswith("127."):
                continue
            try:
                mreq = socket.inet_aton(GROUP) + socket.inet_aton(ip)
                self.sock.setsockopt(socket.IPPROTO_IP,
                                     socket.IP_ADD_MEMBERSHIP, mreq)
                self.joined.add(ip)
            except OSError as e:
                log("group join %s failed: %s" % (ip, e))
        # No default route on the bench (NCM /24 only): the kernel cannot
        # pick an outgoing interface for 224.0.0.251 (ENETUNREACH) — pin it
        # to the first announced interface. Multi-link sets the source of
        # truth per refresh; per-interface sockets can come later.
        for ip in self.ips:
            if not ip.startswith("127."):
                try:
                    self.sock.setsockopt(socket.IPPROTO_IP,
                                         socket.IP_MULTICAST_IF,
                                         socket.inet_aton(ip))
                    return
                except OSError as e:
                    log("multicast if %s failed: %s" % (ip, e))

    def send(self, pkt, dest):
        try:
            self.sock.sendto(pkt, dest)
        except OSError as e:
            log("send %s failed: %s" % (dest, e))

    def announce(self, goodbye=False):
        if not self.ips:
            return
        ttl = 0 if goodbye else 120
        body = b"".join(self.service_records(ttl) + self.a_records(ttl))
        # ptr-meta, ptr-svc, srv, txt, A*n
        ancount = 4 + len(self.ips)
        pkt = struct.pack(">HHHHHH", 0, 0x8400, 0, 0, ancount, 0) + body
        self.send(pkt, (GROUP, self.bind_port))
        log("%s announced (%d records)" %
            ("goodbye" if goodbye else "gratuitous", ancount))

    # -- query path --

    def handle(self, data, addr):
        if len(data) < 12:
            return
        (qid, flags, qd, _an, _ns, _ar) = struct.unpack(">HHHHHH", data[:12])
        if flags & 0x8000:  # a response, not a query
            return
        qend, matched = 12, False
        legacy = addr[1] != self.bind_port
        answer, additional = [], []
        for _ in range(qd):
            qname, off = parse_name(data, qend)
            if qname is None or off + 4 > len(data):
                return
            (qtype, qclass) = struct.unpack(">HH", data[off:off + 4])
            qend = off + 4
            if qclass & 0x7FFF != 1:
                continue
            qu_unicast = bool(qclass & 0x8000)
            a, extra = self.match(qname, qtype, legacy)
            if a:
                matched = True
                answer += a
                additional += extra
        if not matched:
            return
        dest = addr if (legacy or qu_unicast) else (GROUP, self.bind_port)
        self.send(self.build_response(qid, data[12:qend] if legacy else b"",
                                      answer, additional), dest)
        log("answered query from %s (%d+%d records)" %
            (addr, len(answer), len(additional)))

    def match(self, qname, qtype, legacy):
        """Records for one question -> (answer, additional).

        Legacy unicast (RFC 6762 sec. 6.7): TTL capped, cache-flush bit off.
        """
        flush = not legacy
        host, inst = self.host, self.instance
        if qname == host:
            if qtype in (TYPE_A, TYPE_ANY):
                t = TTL_LEGACY if legacy else TTL_HOST
                return self.a_records(t, flush), []
        elif qname == META:
            if qtype in (TYPE_PTR, TYPE_ANY):
                return ([self.ptr_meta(TTL_LEGACY if legacy else TTL_PTR)],
                        [self.ptr_service(TTL_LEGACY if legacy else TTL_PTR),
                         self.srv_record(TTL_LEGACY if legacy
                                         else TTL_SRV_TXT, flush),
                         self.txt_record(TTL_LEGACY if legacy
                                         else TTL_SRV_TXT, flush)]
                        + self.a_records(TTL_LEGACY if legacy else TTL_HOST,
                                         flush))
        elif qname == SVC:
            if qtype in (TYPE_PTR, TYPE_ANY):
                t = TTL_LEGACY if legacy else TTL_PTR
                th = TTL_LEGACY if legacy else TTL_HOST
                return ([self.ptr_service(t)],
                        [self.srv_record(th, flush),
                         self.txt_record(th, flush)] + self.a_records(th,
                                                                      flush))
        elif qname == inst:
            t = TTL_LEGACY if legacy else TTL_SRV_TXT
            th = TTL_LEGACY if legacy else TTL_HOST
            if qtype in (TYPE_SRV, TYPE_ANY):
                return ([self.srv_record(t, flush)], self.a_records(th,
                                                                    flush))
            if qtype == TYPE_TXT:
                return ([self.txt_record(t, flush)], [])
        return [], []

    def build_response(self, qid, question, answer, additional):
        pkt = struct.pack(">HHHHHH", qid, 0x8400,
                          1 if question else 0, len(answer), 0,
                          len(additional)) + question
        return pkt + b"".join(answer) + b"".join(additional)

    # -- main loop --

    def serve(self, announce_on):
        announce_at = []
        if announce_on:
            announce_at = [0.0, 1.0, 2.0]
        next_refresh = 5.0
        start = time.monotonic()
        while True:
            now = time.monotonic() - start
            due = [t for t in announce_at if t <= now] + [next_refresh - now]
            timeout = max(0.05, min(due))
            r, _, _ = select.select([self.sock], [], [], timeout)
            if r:
                data, addr = self.sock.recvfrom(9000)
                try:
                    self.handle(data, addr)
                except Exception as e:  # never die on a malformed packet
                    log("handler error: %r" % e)
            now = time.monotonic() - start
            while announce_at and announce_at[0] <= now:
                announce_at.pop(0)
                self.announce()
            if now >= next_refresh:
                next_refresh = now + REFRESH_SECS
                # simulator: an explicit --ips pins the announced address;
                # the legacy self-heal would otherwise clobber it with every
                # host interface (docker0 etc.) every 15 s
                if getattr(self, "pinned", False):
                    continue
                new = enum_ips()
                if new != self.ips:
                    log("interfaces changed: %s -> %s" % (self.ips, new))
                    self.ips = new
                    self.rejoin_groups()
                    if announce_on:
                        announce_at = [now, now + 1.0, now + 2.0]


# ---------------------------------------------------------------------- main

def parse_args(argv):
    opts = {"label": None, "instance": None, "port": 8080, "ips": None,
            "bind_port": MDNS_PORT, "announce": True}
    i = 0
    while i < len(argv):
        a = argv[i]
        try:
            val = argv[i + 1]
        except IndexError:
            val = None
        if a in ("--label", "--instance", "--port", "--ips", "--bind-port"):
            if val is None:
                sys.stderr.write("regoggles-mdns: %s needs a value\n" % a)
                sys.exit(2)
            opts[a[2:].replace("-", "_")] = val
            i += 2
        elif a == "--no-announce":
            opts["announce"] = False
            i += 1
        elif a in ("-v", "--verbose"):
            global VERBOSE
            VERBOSE = True
            i += 1
        elif a in ("-h", "--help"):
            sys.stdout.write(__doc__)
            sys.exit(0)
        else:
            sys.stderr.write("regoggles-mdns: unknown arg %s\n" % a)
            sys.exit(2)
    return opts


def main():
    opts = parse_args(sys.argv[1:])
    serial_raw, suffix = derive_suffix()
    label = opts["label"] or ("regoggles-" + suffix if suffix else "regoggles")
    instance = opts["instance"] or ("reGoggles-" + suffix if suffix
                                    else "reGoggles")

    # Simulator identity: the jump host has no /etc/regoggles_version and
    # no fw_printenv, so the legacy readers yield empty/garbage TXT values
    # here. Emit a clean fixed identity plus the simulated address (the
    # ip= TXT key is the console's fast path, same as the real responder).
    txt = ["model=reGoggles", "fw=sim-1.0", "slot=A", "path=/"]
    if serial_raw:
        txt.append("serial=" + serial_raw)
    if opts["ips"]:
        txt.append("ip=" + opts["ips"].split(",")[0])

    r = Responder(label, instance, int(opts["port"]), txt,
                  int(opts["bind_port"]))
    r.ips = (opts["ips"].split(",") if opts["ips"] else enum_ips())
    r.pinned = bool(opts["ips"])
    r.rejoin_groups()
    sys.stderr.write("regoggles-mdns: label=%s instance=%s service=%s "
                     "port=%s ips=%s\n" % (label, instance, SVC,
                                           opts["port"], r.ips))
    sys.stderr.flush()

    def on_signal(_sig, _frame):
        raise Stop()

    signal.signal(signal.SIGTERM, on_signal)
    signal.signal(signal.SIGINT, on_signal)
    # survive the launcher's session teardown (dropbear kills the process
    # group at ssh exit; the HUP-immune subshell pattern alone does not
    # cover the python child)
    signal.signal(signal.SIGHUP, signal.SIG_IGN)
    try:
        r.serve(announce_on=opts["announce"])
    except Stop:
        r.announce(goodbye=True)
        return 0
    return 0


if __name__ == "__main__":
    sys.exit(main())
