#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Beken BK7258 UART download client (stdlib only, macOS/Linux).

Speaks the Beken download protocol on UART0 (the board's CH340 port):
short frames  01 E0 FC <len> <cmd> <payload>      -> 04 0E <len> 01 E0 FC <cmd> <payload>
flash frames  01 E0 FC FF F4 <len16> <cmd> <payload> -> 04 0E FF 01 E0 FC F4 <len16> <cmd> <status> <payload>

Getting the bus needs the chip in its boot window: right after a reset the
ROM (or BL2) answers link_check. A running Armino app reboots into that window
when it sees the hex reboot frame or "reboot" on its console; a sleeping or
hung chip needs its reset (CEN) line, so `catch --wait` keeps probing while a
reset happens.

Subcommands:
  listen [secs]                 passive read at --baud (default 115200)
  catch [--wait S]              get the bus, print chip id + flash id, reboot back to the app
  dump OUT [--wait S]           full flash read twice, compared, chip CRC per 64 KiB, reboot
  read START LEN OUT            one range (stays read-only)
  arm OUTDIR                    wait for a reset, full flash read twice into OUTDIR, stay in download mode
  reboot                        send the download reboot command
Every file it writes is readable by its owner only (0600): the flash holds the
SDK token and the device tokens. Writes are not in this tool yet: a full dump
goes back with Beken's BKFIL, the whole file at address 0.
"""
import argparse
import binascii
import fcntl
import hashlib
import os
import select
import struct
import sys
import termios
import time

SHORT_HDR = bytes([0x01, 0xE0, 0xFC])
FLASH_HDR = bytes([0x01, 0xE0, 0xFC, 0xFF, 0xF4])
RSP_SHORT = bytes([0x04, 0x0E])
RSP_FLASH = bytes([0x04, 0x0E, 0xFF, 0x01, 0xE0, 0xFC, 0xF4])

CMD_LINK_CHECK = 0x00
CMD_BL2_LINK_CHECK = 0x02
CMD_GET_CHIP_ID = 0x03
CMD_REBOOT = 0x0E
CMD_SET_BAUD = 0x0F
CMD_CHECK_CRC = 0x10
FCMD_READ_4K = 0x09
FCMD_GET_MID = 0x0E

CHIP_ID_REGS = (0x44010004, 0x00800000, 0x34010004)
APP_REBOOT_HEX = bytes([0x01, 0xE0, 0xFC, 0x05, 0xFE, 0x95, 0x27, 0x95, 0x27])
APP_REBOOT_ASCII = b"reboot\r\n"

IOSSIOSPEED = 0x80045402  # macOS


def short_frame(cmd, payload=b""):
    payload = bytes(payload)
    return SHORT_HDR + bytes([1 + len(payload), cmd]) + payload


def flash_frame(cmd, payload=b""):
    payload = bytes(payload)
    n = 1 + len(payload)
    return FLASH_HDR + bytes([n & 0xFF, n >> 8, cmd]) + payload


def crc32_beken(data, crc=0xFFFFFFFF):
    # Same table as zlib; Beken's CHECK_CRC returns the register without the final inversion.
    return (binascii.crc32(data, crc ^ 0xFFFFFFFF) ^ 0xFFFFFFFF) & 0xFFFFFFFF


def write_private(path, data):
    """Writes PATH readable by its owner only, an existing file too (its old mode would stay otherwise)."""
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "wb") as f:
        os.fchmod(f.fileno(), 0o600)
        f.write(data)


class Port:
    def __init__(self, path, baud):
        self.path = path
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        self.buf = bytearray()
        self.set_baud(baud)

    def set_baud(self, baud):
        attrs = termios.tcgetattr(self.fd)
        attrs[0] = 0
        attrs[1] = 0
        attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
        attrs[3] = 0
        attrs[6][termios.VMIN] = 0
        attrs[6][termios.VTIME] = 0
        std = getattr(termios, "B%d" % baud, None)
        if std is not None:
            attrs[4] = attrs[5] = std
            termios.tcsetattr(self.fd, termios.TCSANOW, attrs)
        else:
            attrs[4] = attrs[5] = termios.B115200
            termios.tcsetattr(self.fd, termios.TCSANOW, attrs)
            fcntl.ioctl(self.fd, IOSSIOSPEED, struct.pack("I", baud))
        self.baud = baud

    def write(self, data):
        view = memoryview(data)
        while view:
            _, w, _ = select.select([], [self.fd], [], 1.0)
            if not w:
                raise IOError("write stalled")
            n = os.write(self.fd, view)
            view = view[n:]

    def drain_out(self):
        termios.tcdrain(self.fd)

    def flush_in(self):
        termios.tcflush(self.fd, termios.TCIFLUSH)
        self.buf.clear()

    def fill(self, timeout):
        r, _, _ = select.select([self.fd], [], [], timeout)
        if r:
            try:
                chunk = os.read(self.fd, 65536)
            except BlockingIOError:
                chunk = b""
            self.buf.extend(chunk)
            return len(chunk)
        return 0

    def close(self):
        os.close(self.fd)

    # frame matching: returns ("short", cmd, payload) or ("flash", cmd, status, payload)
    def next_frame(self, deadline):
        while True:
            fr = self._peek()
            if fr is not None:
                return fr
            left = deadline - time.monotonic()
            if left <= 0:
                return None
            self.fill(min(left, 0.05))

    def _peek(self):
        b = self.buf
        while True:
            i = b.find(RSP_SHORT)
            if i < 0:
                if len(b) > 1:
                    del b[:-1]
                return None
            if i > 0:
                del b[:i]
            if len(b) < 3:
                return None
            if b[2] == 0xFF:
                if len(b) < 9:
                    return None
                if bytes(b[:7]) != RSP_FLASH:
                    del b[:1]
                    continue
                n = b[7] | (b[8] << 8)
                if len(b) < 9 + n:
                    return None
                body = bytes(b[9:9 + n])
                del b[:9 + n]
                if n < 2:   # no command and status: dropped, as a lost answer
                    continue
                return ("flash", body[0], body[1], body[2:])
            n = b[2]
            if n < 4:
                del b[:1]
                continue
            if len(b) < 3 + n:
                return None
            body = bytes(b[3:3 + n])
            if body[:3] != SHORT_HDR:
                del b[:1]
                continue
            del b[:3 + n]
            return ("short", body[3], body[4:])


class Client:
    def __init__(self, port, log=print):
        self.p = port
        self.log = log
        self.target = None

    def _wait(self, want, timeout):
        deadline = time.monotonic() + timeout
        while True:
            fr = self.p.next_frame(deadline)
            if fr is None:
                return None
            if want(fr):
                return fr

    def short(self, cmd, payload=b"", rsp_cmd=None, timeout=0.5):
        self.p.flush_in()
        self.p.write(short_frame(cmd, payload))
        rc = cmd if rsp_cmd is None else rsp_cmd
        return self._wait(lambda f: f[0] == "short" and f[1] == rc, timeout)

    def flash(self, cmd, payload=b"", timeout=2.0, retries=3):
        last = None
        for _ in range(retries):
            self.p.flush_in()
            self.p.write(flash_frame(cmd, payload))
            fr = self._wait(lambda f: f[0] == "flash" and f[1] == cmd, timeout)
            if fr is None:
                last = "timeout"
                continue
            if fr[2] == 1:  # busy
                time.sleep(0.01)
                last = "busy"
                continue
            if fr[2] != 0:
                raise IOError("flash cmd 0x%02x status 0x%02x" % (cmd, fr[2]))
            return fr[3]
        raise IOError("flash cmd 0x%02x failed: %s" % (cmd, last))

    def get_bus(self, wait_s=10.0, soft=True, soft_every=2.0, quiet_probe_s=0.004):
        probe = short_frame(CMD_LINK_CHECK) + short_frame(CMD_BL2_LINK_CHECK)
        t_end = time.monotonic() + wait_s
        next_soft = time.monotonic()
        soft_n = 0
        self.p.flush_in()
        while time.monotonic() < t_end:
            now = time.monotonic()
            if soft and now >= next_soft:
                self.p.write(APP_REBOOT_HEX if soft_n % 2 == 0 else APP_REBOOT_ASCII)
                soft_n += 1
                next_soft = now + soft_every
            self.p.write(probe)
            deadline = time.monotonic() + quiet_probe_s
            while True:
                fr = self.p.next_frame(deadline)
                if fr is None:
                    break
                if fr[0] == "short" and fr[1] in (1, 3) and fr[2][:1] == b"\x00":
                    self.target = "bootrom" if fr[1] == 1 else "bl2"
                    time.sleep(0.05)
                    self.p.flush_in()
                    return self.target
        return None

    def link_ok(self, tries=20):
        probe = short_frame(CMD_LINK_CHECK) + short_frame(CMD_BL2_LINK_CHECK)
        for _ in range(tries):
            self.p.flush_in()
            self.p.write(probe)
            fr = self._wait(lambda f: f[0] == "short" and f[1] in (1, 3), 0.05)
            if fr:
                return True
        return False

    def chip_id(self):
        for reg in CHIP_ID_REGS:
            fr = self.short(CMD_GET_CHIP_ID, struct.pack("<I", reg), timeout=0.5)
            if fr and len(fr[2]) >= 8:
                r, cid = struct.unpack("<II", fr[2][:8])
                if r == reg and cid not in (0, 0xFFFFFFFF):
                    return reg, cid
        return None

    def flash_mid(self):
        pl = self.flash(FCMD_GET_MID, bytes([0x9F, 0, 0, 0]), timeout=0.5, retries=5)
        if len(pl) < 4:
            raise IOError("flash id: %d bytes" % len(pl))
        return struct.unpack("<I", pl[:4])[0] >> 8

    def set_baud(self, baud, delay_ms=20):
        old = self.p.baud
        self.p.flush_in()
        self.p.write(short_frame(CMD_SET_BAUD, struct.pack("<I", baud) + bytes([delay_ms])))
        self.p.drain_out()
        time.sleep(delay_ms / 2000.0)
        self.p.set_baud(baud)
        fr = self._wait(lambda f: f[0] == "short" and f[1] == CMD_SET_BAUD, 0.5)
        if fr and len(fr[2]) >= 4 and struct.unpack("<I", fr[2][:4])[0] == baud:
            return True
        if self.link_ok():
            return True
        self.p.set_baud(old)
        self.link_ok()
        return False

    def best_baud(self, rates):
        for b in rates:
            if b == self.p.baud:
                return b
            if self.set_baud(b):
                return b
        return self.p.baud

    def read4k(self, addr):
        pl = self.flash(FCMD_READ_4K, struct.pack("<I", addr), timeout=3.0, retries=4)
        a = struct.unpack("<I", pl[:4])[0] if len(pl) >= 4 else None
        if a != addr or len(pl) != 4100:
            raise IOError("read4k 0x%x: got addr %s len %d" % (addr, "none" if a is None else "0x%x" % a, len(pl)))
        return pl[4:]

    def chip_crc(self, start, end_incl):
        fr = self.short(CMD_CHECK_CRC, struct.pack("<II", start, end_incl), timeout=5.0)
        if not fr or len(fr[2]) < 4:
            raise IOError("check_crc 0x%x-0x%x: no answer" % (start, end_incl))
        return struct.unpack("<I", fr[2][:4])[0]

    def reboot(self):
        self.p.write(short_frame(CMD_REBOOT, bytes([0xA5])))
        self.p.drain_out()


def read_range(c, start, length, verify_block=0x10000, progress=True):
    """LENGTH bytes from START, read in whole 4 KiB pages, each verify_block and the last partial one checked
    against the chip's CRC."""
    out = bytearray()
    t0 = time.monotonic()
    addr = start
    done = 0
    while addr < start + length:
        out += c.read4k(addr)
        addr += 0x1000
        done = addr - start
        if verify_block and done % verify_block == 0:
            blk = bytes(out[done - verify_block:done])
            want = crc32_beken(blk)
            got = c.chip_crc(addr - verify_block, addr - 1)
            if want != got:
                raise IOError("CRC mismatch 0x%x: local %08x chip %08x" % (addr - verify_block, want, got))
        if progress and done % 0x100000 == 0:
            rate = done / max(1e-6, time.monotonic() - t0) / 1024
            print("  0x%07x  %.0f KiB/s" % (addr, rate), flush=True)
    tail = done % verify_block if verify_block else 0
    if tail:
        want = crc32_beken(bytes(out[done - tail:done]))
        got = c.chip_crc(addr - tail, addr - 1)
        if want != got:
            raise IOError("CRC mismatch 0x%x: local %08x chip %08x" % (addr - tail, want, got))
    return bytes(out[:length])


def open_session(args):
    p = Port(args.port, 115200)
    c = Client(p)
    tgt = c.get_bus(wait_s=args.wait, soft=not args.no_soft)
    if not tgt:
        p.close()
        print("NO_BUS: no link_check answer in %.0f s" % args.wait)
        sys.exit(4)
    print("BUS %s" % tgt)
    return p, c


def identify(c):
    cid = c.chip_id()
    print("CHIP_ID %s" % ("reg 0x%08x id 0x%08x" % cid if cid else "none"))
    mid = c.flash_mid()
    size = 1 << (mid >> 16 & 0xFF) if (mid >> 16 & 0xFF) in range(18, 26) else 0
    print("FLASH_MID 0x%06x size %d" % (mid, size))
    return cid, mid, size


def address(text, least=0):
    """An address or a length (decimal or 0x hex) of at least LEAST, checked before the port or the output opens."""
    try:
        v = int(text, 0)
    except ValueError:
        raise argparse.ArgumentTypeError("%r is not a number" % text)
    if v < least:
        raise argparse.ArgumentTypeError("%s is below %d" % (text, least))
    return v


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", required=True)
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--work-baud", type=int, default=2000000)
    ap.add_argument("--wait", type=float, default=10.0)
    ap.add_argument("--no-soft", action="store_true", help="don't send the app reboot frames")
    ap.add_argument("--stay", action="store_true", help="leave the chip in download mode")
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("listen"); s.add_argument("secs", type=float, nargs="?", default=10)
    sub.add_parser("catch")
    s = sub.add_parser("dump"); s.add_argument("out")
    s = sub.add_parser("read"); s.add_argument("start", type=address)
    s.add_argument("length", type=lambda t: address(t, 1)); s.add_argument("out")
    sub.add_parser("reboot")
    s = sub.add_parser("arm", help="wait for a reset, dump twice, set 115200, stay in download mode"); s.add_argument("outdir")
    args = ap.parse_args()

    if args.cmd == "listen":
        p = Port(args.port, args.baud)
        end = time.monotonic() + args.secs
        while time.monotonic() < end:
            p.fill(0.2)
        sys.stdout.buffer.write(bytes(p.buf))
        print("\n[%d bytes]" % len(p.buf))
        return

    if args.cmd == "reboot":
        p = Port(args.port, 115200)
        Client(p).reboot()
        print("REBOOT sent")
        return

    p, c = open_session(args)
    try:   # from here on the chip is in download mode: always reboot it (unless --stay) and close the port
        cid, mid, size = identify(c)
        if args.cmd == "catch":
            return
        if args.work_baud and args.work_baud != 115200:
            rates = [r for r in (args.work_baud, 1500000, 921600) if r <= args.work_baud] + [115200]
            got = c.best_baud(rates)
            print("BAUD %d" % got, flush=True)
        if args.cmd == "read":
            start, length = args.start, args.length
            data = read_range(c, start, length)
            write_private(args.out, data)
            print("READ 0x%x+0x%x sha256 %s" % (start, length, hashlib.sha256(data).hexdigest()))
        elif args.cmd == "dump":
            if not size:
                print("unknown flash size from MID 0x%06x" % mid)
                sys.exit(6)
            d1 = read_range(c, 0, size)
            h1 = hashlib.sha256(d1).hexdigest()
            print("DUMP1 sha256 %s" % h1)
            d2 = read_range(c, 0, size)
            h2 = hashlib.sha256(d2).hexdigest()
            print("DUMP2 sha256 %s" % h2)
            if d1 != d2:
                print("DUMPS DIFFER")
                sys.exit(7)
            write_private(args.out, d1)
            print("DUMP OK %s %d bytes sha256 %s" % (args.out, size, h1))
        elif args.cmd == "arm":
            if not size:
                print("unknown flash size from MID 0x%06x" % mid)
                sys.exit(6)
            os.makedirs(args.outdir, mode=0o700, exist_ok=True)
            stamp = time.strftime("%Y%m%d-%H%M%S")
            d1 = read_range(c, 0, size)
            d2 = read_range(c, 0, size)
            h1 = hashlib.sha256(d1).hexdigest(); h2 = hashlib.sha256(d2).hexdigest()
            print("DUMP1 sha256 %s\nDUMP2 sha256 %s" % (h1, h2))
            path = os.path.join(args.outdir, "bk7258-stock-full-%s.bin" % stamp)
            write_private(path, d1)
            if d1 != d2:
                write_private(path + ".read2", d2)
            write_private(os.path.join(args.outdir, "bk7258-stock-full-%s.json" % stamp),
                          ('{"chip_id": "%s", "flash_mid": "0x%06x", "size": %d, "sha256_read1": "%s", "sha256_read2": "%s", "bus": "%s"}\n'
                           % ("0x%08x" % cid[1] if cid else "", mid, size, h1, h2, c.target)).encode())
            print(("DUMP OK %s" if d1 == d2 else "DUMPS DIFFER %s") % path, flush=True)
            if c.p.baud != 115200:
                c.set_baud(115200)
            args.stay = True
            print("STAYING in download mode at 115200", flush=True)
            if d1 != d2:
                sys.exit(7)
    finally:
        if not args.stay:
            if c.p.baud != 115200:
                pass  # the reboot command works at any agreed rate
            c.reboot()
            print("REBOOT sent")
        p.close()


if __name__ == "__main__":
    main()
