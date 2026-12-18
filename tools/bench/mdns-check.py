#!/usr/bin/env python3
"""mdns-check.py — the glasses' mDNS responder seen from a second machine
(python3 stdlib only; no password needed):

    RG_HOST=<glasses address> python3 mdns-check.py [expected-name]

A legacy (unicast) query from an ephemeral port, a standard multicast query
from port 5353 with the group joined on the interface that reaches the
glasses, then 17 s of listening for the 15 s unsolicited announce. With
[expected-name] the announced instance must equal it (the device name,
sys.name). PASS/FAIL lines; exit 1 when any check failed."""
import os, re, socket, struct, subprocess, sys, time

HOST = os.environ.get("RG_HOST", "")
SVC = "_regoggles._tcp.local"
GROUP = "224.0.0.251"
n_pass = n_fail = 0


def check(ok, what, detail=""):
    global n_pass, n_fail
    n_pass, n_fail = n_pass + (1 if ok else 0), n_fail + (0 if ok else 1)
    print(("PASS: " if ok else "FAIL: ") + what + ("" if ok else "  — %s" % str(detail)[:300]))


def qname(name):
    return b"".join(bytes([len(l)]) + l.encode() for l in name.split(".")) + b"\0"


def parse_name(pkt, off):
    labels = []
    while True:
        l = pkt[off]
        if l == 0:
            off += 1
            break
        if l & 0xC0 == 0xC0:
            ptr = ((l & 0x3F) << 8) | pkt[off + 1]
            tail, _ = parse_name(pkt, ptr)
            labels.append(tail)
            off += 2
            return ".".join(x for x in labels if x), off
        labels.append(pkt[off + 1:off + 1 + l].decode(errors="replace"))
        off += 1 + l
    return ".".join(labels), off


def records(pkt):
    """{type: [values]} of every record in the packet (PTR instance, SRV
    target, TXT keys, A addresses); None when it is not a response."""
    if len(pkt) < 12 or not pkt[2] & 0x80:
        return None
    off = 12
    for _ in range(struct.unpack(">H", pkt[4:6])[0]):
        while pkt[off]:                       # the echoed question
            off += 2 if pkt[off] & 0xC0 == 0xC0 else 1 + pkt[off]
        off += 1 + 4
    out = {"ptr": [], "srv": [], "txt": {}, "a": []}
    total = sum(struct.unpack(">H", pkt[i:i + 2])[0] for i in (6, 8, 10))
    for _ in range(total):
        name, off = parse_name(pkt, off)
        typ, cls, ttl, rdl = struct.unpack(">HHIH", pkt[off:off + 10])
        off += 10
        rd = pkt[off:off + rdl]
        if typ == 12:
            out["ptr"].append(parse_name(pkt, off)[0].split(".")[0])
        elif typ == 33:
            out["srv"].append(parse_name(pkt, off + 6)[0])
        elif typ == 16:
            pos = 0
            while pos < rdl:
                cl = rd[pos]
                pos += 1
                kv = rd[pos:pos + cl].decode(errors="replace")
                pos += cl
                k, _, v = kv.partition("=")
                out["txt"][k] = v
        elif typ == 1:
            out["a"].append(socket.inet_ntoa(rd))
        off += rdl
    return out


def question():
    return struct.pack(">HHHHHH", 0, 0, 1, 0, 0, 0) + qname(SVC) + struct.pack(">HH", 12, 1)


def ifaddr():
    rt = subprocess.run(["ip", "route", "get", HOST], capture_output=True, text=True).stdout
    m = re.search(r"src (\d+\.\d+\.\d+\.\d+)", rt)
    if not m:
        dev = re.search(r"dev (\S+)", rt)
        if not dev:
            return None
        m = re.search(r"inet (\d+\.\d+\.\d+\.\d+)", subprocess.run(
            ["ip", "-o", "-4", "addr", "show", "dev", dev.group(1)],
            capture_output=True, text=True).stdout)
    return m.group(1) if m else None


def main():
    if not HOST:
        print("RG_HOST is not set")
        return 2
    want = sys.argv[1] if len(sys.argv) > 1 else None
    src = ifaddr()
    q = question()

    # legacy querier: ephemeral port, reply unicast
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(0.5)
    s.bind(("0.0.0.0", 0))
    s.sendto(q, (HOST, 5353))
    t0 = time.time(); r = None
    while time.time() - t0 < 3 and r is None:
        try:
            pkt, addr = s.recvfrom(1500)
        except socket.timeout:
            continue
        if addr[0] == HOST and (rr := records(pkt)):
            r = rr
    s.close()
    check(r is not None, "a legacy (unicast) query is answered within 3 s")
    if r is None:
        return 1
    inst = r["ptr"][0] if r["ptr"] else None
    print("     announced: %s  srv %s  txt %s  a %s" % (inst, r["srv"], r["txt"], r["a"]))
    check(inst is not None, "the answer carries the PTR")
    check(r["srv"] == ["%s.local" % inst], "the SRV target is <instance>.local", r["srv"])
    check(r["txt"].get("model") == "reGoggles" and bool(r["txt"].get("fw")) and
          r["txt"].get("ip") in r["a"], "TXT model/fw/ip are filled and ip matches an A record", r["txt"])
    if want is not None:
        check(inst == want, "the instance is the device name %s" % want, inst)

    # standard querier: port 5353, group joined, multicast answer
    if src:
        m = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        m.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        m.bind(("0.0.0.0", 5353))
        m.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP,
                     struct.pack("4s4s", socket.inet_aton(GROUP), socket.inet_aton(src)))
        m.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(src))
        m.settimeout(0.5)
        m.sendto(q, (GROUP, 5353))
        t0 = time.time(); answered = None; n = 0; announced = None
        while time.time() - t0 < 17:
            try:
                pkt, addr = m.recvfrom(1500)
            except socket.timeout:
                continue
            if addr[0] != HOST or addr[1] != 5353:
                continue
            rr = records(pkt)
            if not rr:
                continue
            n += 1
            if answered is None and rr["ptr"]:
                answered = rr["ptr"][0]
            if not struct.unpack(">H", pkt[4:6])[0] and rr["ptr"]:
                announced = rr["ptr"][0]
        m.close()
        check(answered == inst, "a standard (multicast) query is answered", answered)
        check(announced == inst, "the 15 s unsolicited announce carries the same instance", announced)
        check(n <= 4, "at most 4 datagrams from the glasses in 17 s (no storm)", n)
    else:
        print("SKIP: no interface address found for the multicast test")
    print("==== %d checks, %d passed, %d failed ====" % (n_pass + n_fail, n_pass, n_fail))
    return 0 if not n_fail else 1


if __name__ == "__main__":
    sys.exit(main())
