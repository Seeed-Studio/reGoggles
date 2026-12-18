#!/usr/bin/env python3
"""ATT-level client for the reGoggles BLE pipe (no BlueZ bearer logic).

Why: the glasses are dual-mode. Once bonded (LE Secure Connections with
cross-transport key derivation), BlueZ's Connect() takes the BR/EDR leg and
its GATT bearer follows "last used" — so bleak-based tools cannot reach FF13/
FF12 on such a host. This client creates the LE link at the kernel level and
speaks ATT directly over the L2CAP channel:

    sudo hcitool -i hci0 lecc 01:02:03:04:05:5D     # LE link (encrypted
                                                     # with the stored LTK)
    sudo python3 ble-att.py [--soak N] [method ...]  # this file

It exposes the subset of tools/bench/ble-fulltest.py's Pipe that
tools/bench/ble-api.py uses (connect/req/raw/disconnect, services,
reassembled, raw_frames, inbox), so the API check can run over it with
`--att`. Same wire format: FF13 write-command {"m","p","id"} → FF12
notifications, fragments {id,seq,total,d(base64)} reassembled in order.

Needs root (ATT channel) and a bond on this host (the WQ requires an
encrypted link for FF11).
"""
from __future__ import annotations

import argparse
import asyncio
import base64
import ctypes
import json
import os
import socket
import struct
import subprocess
import sys
import threading
import time

AF_BLUETOOTH = 31
BTPROTO_L2CAP = 0
BDADDR_LE_PUBLIC = 0x01
ATT_CID = 4
FF11 = "0000ff11-0000-1000-8000-00805f9b34fb"
FF12 = "0000ff12-0000-1000-8000-00805f9b34fb"
FF13 = "0000ff13-0000-1000-8000-00805f9b34fb"
HCI = "hci0"


def _addr_bytes(addr: str) -> bytes:
    return bytes(int(x, 16) for x in reversed(addr.split(":")))


def _uuid16(uuid: str) -> int:
    return int(uuid[:8], 16)


def le_link_up(addr: str) -> bool:
    out = subprocess.run(["hcitool", "con"], capture_output=True, text=True).stdout
    return any(("LE " + addr) in line and "state 1" in line for line in out.splitlines())


def le_connect(addr: str, timeout: float = 40.0) -> bool:
    """Create the LE link from the kernel (hcitool lecc); hcitool's own wait
    often reports a timeout although the link is up, so poll hcitool con."""
    if le_link_up(addr):
        return True
    # hcitool's own wait is short and cancels the attempt on expiry; the WQ
    # also restarts advertising a few seconds after a link drops — so retry
    t = time.time()
    while time.time() - t < timeout:
        try:
            subprocess.run(["hcitool", "-i", HCI, "lecc", addr], capture_output=True, timeout=20)
        except subprocess.TimeoutExpired:
            pass
        for _ in range(8):
            if le_link_up(addr):
                return True
            time.sleep(0.25)
    return False


class _Svc:
    def __init__(self, uuid: str, start: int, end: int, chars=None):
        self.uuid, self.start, self.end = uuid, start, end
        self.characteristics = chars or []


class _Char:
    def __init__(self, uuid: str, value_handle: int, props: int, decl: int, end: int):
        self.uuid, self.value_handle, self.props, self.handle, self.end = uuid, value_handle, props, value_handle, end
        self.descriptors = []


class AttPipe:
    """Same surface as ble-fulltest.Pipe for the calls ble-api.py makes."""

    def __init__(self, addr: str, mtu: int = 512):
        self.addr, self.mtu = addr, mtu
        self.s = None
        self.cl = None          # ble-api.py reads p.cl.services
        self.pending, self.frag, self.inbox = {}, {}, []
        self.nid, self.reassembled, self.raw_frames = 1, 0, 0
        self.ff13 = self.ff12 = self.cccd = None
        self.trace = []         # (t, bytes) of every notification
        self.stats = {"notes": 0, "bytes": 0}

    # ── link ──────────────────────────────────────────────────────
    async def connect(self, tries: int = 6):
        loop = asyncio.get_running_loop()
        ok = await loop.run_in_executor(None, le_connect, self.addr)
        if not ok:
            raise ConnectionError("LE link did not come up (hcitool lecc)")
        await loop.run_in_executor(None, self._open)
        self.cl = self

    def _open(self):
        s = socket.socket(AF_BLUETOOTH, socket.SOCK_SEQPACKET, BTPROTO_L2CAP)
        # Python's own address tuples do not cover L2CAP cid 4: the ATT
        # channel is addressed through the C struct directly
        # struct sockaddr_l2 (include/net/bluetooth/l2cap.h): family, psm,
        # bdaddr, cid, bdaddr_type — cid comes AFTER the address
        sa_peer = struct.pack("<HH6sHB", AF_BLUETOOTH, 0, _addr_bytes(self.addr), ATT_CID, BDADDR_LE_PUBLIC)
        sa_any = struct.pack("<HH6sHB", AF_BLUETOOTH, 0, bytes(6), ATT_CID, BDADDR_LE_PUBLIC)
        libc = ctypes.CDLL(None, use_errno=True)
        # net/bluetooth/l2cap_sock.c: connect() needs a bound socket, and
        # bind() only takes a local (or ANY) address — bind ANY on the ATT
        # cid with the LE type, then connect the peer
        SOL_BLUETOOTH, BT_SECURITY = 274, 4
        libc.setsockopt(s.fileno(), SOL_BLUETOOTH, BT_SECURITY, struct.pack("<BB", 2, 0), 2)
        if libc.bind(s.fileno(), sa_any, len(sa_any)) != 0:
            e = ctypes.get_errno()
            raise OSError(e, "bind: " + os.strerror(e))
        if libc.connect(s.fileno(), sa_peer, len(sa_peer)) != 0:
            e = ctypes.get_errno()
            raise OSError(e, os.strerror(e))
        s.settimeout(5.0)
        self.s = s
        self.mtu = self._exchange_mtu()
        self._discover()

    def _pdu(self, op: int, payload: bytes = b"") -> bytes:
        self.s.send(struct.pack("<B", op) + payload)
        return self.s.recv(self.mtu)

    def _exchange_mtu(self) -> int:
        r = self._pdu(0x02, struct.pack("<H", self.mtu))
        if r and r[0] == 0x03:
            return min(self.mtu, struct.unpack_from("<H", r, 1)[0])
        return 23

    def _read_by(self, op: int, start: int, end: int, uuid: int):
        out, cur = [], start
        while cur <= end:
            r = self._pdu(op, struct.pack("<HHH", cur, end, uuid))
            if not r or r[0] != op + 1:
                break
            ln = r[1]                      # entry length; count follows from the PDU size
            if ln == 0 or (len(r) - 2) % ln:
                break
            n = (len(r) - 2) // ln
            for i in range(n):
                off = 2 + i * ln
                item = r[off:off + ln]
                if op == 0x10:      # handle range + uuid
                    out.append((struct.unpack_from("<H", item, 0)[0], struct.unpack_from("<H", item, 2)[0], item[4:]))
                else:               # handle + value
                    out.append((struct.unpack_from("<H", item, 0)[0], item[2:]))
            last = out[-1][0]
            if last <= cur:
                break
            cur = last + 1
        return out

    def _discover(self):
        self.services = []
        for start, end, u in self._read_by(0x10, 0x0001, 0xFFFF, 0x2800):
            uuid = "%08x-0000-1000-8000-00805f9b34fb" % struct.unpack("<H", u)[0] if len(u) == 2 else u.hex()
            svc = _Svc(uuid, start, end)
            decls = self._read_by(0x08, start, end, 0x2803)
            for i, (h, v) in enumerate(decls):
                props, vh = v[0], struct.unpack_from("<H", v, 1)[0]
                cu = "%08x-0000-1000-8000-00805f9b34fb" % struct.unpack_from("<H", v, 3)[0] if len(v) == 5 else v[3:].hex()
                ch = _Char(cu, vh, props, h, (decls[i + 1][0] - 1) if i + 1 < len(decls) else end)
                for dh, dv in self._read_by(0x08, vh + 1, ch.end, 0x2902):
                    ch.descriptors.append((dh, dv))
                    if cu == FF12:
                        self.cccd = dh
                svc.characteristics.append(ch)
                if cu == FF13:
                    self.ff13 = vh
                elif cu == FF12:
                    self.ff12 = vh
            self.services.append(svc)

    async def disconnect(self):
        if self.s is not None:
            try:
                self.s.close()
            except OSError:
                pass
            self.s = None
        self.cl = None

    # ── ATT ───────────────────────────────────────────────────────
    def _write(self, handle: int, value: bytes, command: bool):
        self.s.send(struct.pack("<BH", 0x52 if command else 0x12, handle) + value)
        if not command:
            r = self.s.recv(self.mtu)
            if not r or r[0] != 0x13:
                raise ConnectionError("ATT write refused: %s" % (r[:4].hex() if r else "eof"))

    def _enable_notify(self):
        self._write(self.cccd, b"\x01\x00", command=False)

    async def start_notify(self):
        loop = asyncio.get_running_loop()
        if self.ff12 is None or self.ff13 is None or self.cccd is None:
            raise ConnectionError("FF11 pipe not found (ff13=%s ff12=%s cccd=%s)" % (self.ff13, self.ff12, self.cccd))
        await loop.run_in_executor(None, self._enable_notify)

    def _reader_thread(self):
        """Deliver notifications to the loop thread. Started after the CCCD
        write so it never consumes a Write Response."""
        s = self.s
        s.settimeout(0.5)
        while self.s is s:
            try:
                r = s.recv(self.mtu)
            except (socket.timeout, TimeoutError):
                continue
            except OSError:
                break
            if not r:
                break
            if r[0] == 0x1B:
                self.raw_frames += 1
                self.stats["notes"] += 1
                self.stats["bytes"] += len(r)
                data = bytes(r[3:])
                self.trace.append((time.time(), data))
                self.loop.call_soon_threadsafe(self.on_notify, data)
            else:
                self.trace.append((time.time(), r))

    def start_reader(self):
        self.loop = asyncio.get_running_loop()
        threading.Thread(target=self._reader_thread, daemon=True).start()

    # ── pipe (same shape as ble-fulltest.Pipe) ────────────────────
    def on_notify(self, data: bytes):
        try:
            j = json.loads(data.decode(errors="replace"))
        except Exception:
            self.inbox.append({"_raw": data[:40].decode(errors="replace")})
            return
        self.inbox.append(j)
        rid = j.get("id")
        if "seq" in j and "d" in j:          # fragment
            acc = self.frag.setdefault(rid, {})
            acc[j["seq"]] = j["d"]
            if len(acc) < int(j.get("total", 0)):
                return
            raw = base64.b64decode("".join(acc[k] for k in sorted(acc)))
            del self.frag[rid]
            j = json.loads(raw.decode(errors="replace"))
            self.reassembled += 1
        fut = self.pending.pop(rid, None)
        if fut and not fut.done():
            fut.set_result(j)

    async def raw(self, payload: bytes, timeout: float = 10):
        if self.s is None:
            raise ConnectionError("not connected")
        loop = asyncio.get_running_loop()
        await loop.run_in_executor(None, self._write, self.ff13, payload, True)

    async def req(self, m: str, p: dict | None = None, timeout: float = 10, _id: int | None = None) -> dict:
        loop = asyncio.get_running_loop()
        rid = _id if _id is not None else self.nid
        if _id is None:
            self.nid += 1
        body = json.dumps({"m": m, "p": p or {}, "id": rid}, separators=(",", ":")).encode()
        fut = loop.create_future()
        self.pending[rid] = fut
        try:
            await loop.run_in_executor(None, self._write, self.ff13, body, True)
            return await asyncio.wait_for(fut, timeout)
        finally:
            self.pending.pop(rid, None)

    async def fire(self, m: str, p: dict | None = None, timeout: float = 6, _id: int | None = None) -> dict:
        return await self.req(m, p, timeout, _id)


async def amain(a):
    p = AttPipe(a.addr)
    await p.connect()
    p.loop = asyncio.get_running_loop()
    await p.start_notify()
    p.start_reader()
    print("LE link: encrypted=%s  MTU=%d  FF13=0x%04X FF12=0x%04X CCCD=0x%04X  services=%s" % (
        "ENCRYPT" in subprocess.run("hcitool con", shell=True, capture_output=True, text=True).stdout, p.mtu,
        p.ff13, p.ff12, p.cccd, [s.uuid[:8] for s in p.services]))
    methods = a.methods or ["sys.info", "sys.peripherals", "sys.peripherals", "sys.health"]
    for m in methods:
        obj, meth = m.split(".", 1)
        t = time.time(); n0 = len(p.trace)
        try:
            r = await p.req("POST /v1/call", {"object": "regoggles." + obj, "method": meth, "args": {}})
            n = len(json.dumps(r, separators=(",", ":")))
            print("%-20s code=%s %5dB %4.0f ms  notes=%d reassembled=%d" % (m, r.get("code"), n, (time.time() - t) * 1000, len(p.trace) - n0, p.reassembled))
        except Exception as e:
            print("%-20s FAILED after %.1fs: %r  notes=%d" % (m, time.time() - t, e, len(p.trace) - n0))
        for ts, d in p.trace[n0:]:
            print("      +%4.0f ms %4d B  %s" % ((ts - t) * 1000, len(d), d[:64].decode(errors="replace")))
    print("pipe stats:", p.stats, "reassembled:", p.reassembled)
    await p.disconnect()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--addr", default=os.environ.get("RG_BLE_ADDR", "01:02:03:04:05:5D"))
    ap.add_argument("--hci", default=HCI)
    ap.add_argument("methods", nargs="*", help="object.method entries to call (default: a few status calls)")
    a = ap.parse_args()
    globals()["HCI"] = a.hci
    asyncio.run(amain(a))


if __name__ == "__main__":
    if os.geteuid() != 0:
        sys.exit("run as root: sudo python3 ble-att.py (ATT channel)")
    main()
