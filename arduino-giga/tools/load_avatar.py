#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
"""Side-load a development RGB565LE+A8 still; never labels it SDK-synced."""
import argparse
import fcntl
import json
import os
from pathlib import Path
import select
import struct
import termios
import time
import zlib


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="/dev/cu.usbmodem1101")
    ap.add_argument("--raw-file", required=True)
    ap.add_argument("--width", type=int, required=True)
    ap.add_argument("--height", type=int, required=True)
    ap.add_argument("--golden")
    ap.add_argument("--report", required=True)
    args = ap.parse_args()
    if not 1 <= args.width <= 466 or not 1 <= args.height <= 466:
        raise RuntimeError("Invalid image dimensions")
    data = Path(args.raw_file).read_bytes()
    if len(data) != args.width * args.height * 3:
        raise RuntimeError("Expected complete RGB565LE plus A8 planes")
    fd = os.open(args.port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    attrs = termios.tcgetattr(fd)
    attrs[0] = attrs[1] = attrs[3] = 0
    attrs[2] = termios.CLOCAL | termios.CREAD | termios.CS8
    attrs[4] = attrs[5] = termios.B115200
    attrs[6][termios.VMIN] = attrs[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    fcntl.ioctl(fd, termios.TIOCMBIS, struct.pack("I", termios.TIOCM_DTR))
    pending = b""

    def line(timeout=10):
        nonlocal pending
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if b"\n" in pending:
                raw, pending = pending.split(b"\n", 1)
                text = raw.decode("ascii", errors="replace").strip()
                if text.startswith("MG_GIGA ERROR"):
                    raise RuntimeError(text)
                return text
            ready, _, _ = select.select([fd], [], [], max(0, deadline-time.monotonic()))
            if ready:
                chunk = os.read(fd, 4096)
                if not chunk:
                    raise RuntimeError("USB serial stream closed")
                pending += chunk
        raise TimeoutError("No expected firmware response")

    def until(prefix, timeout=15):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            text = line(max(0.1, deadline-time.monotonic()))
            if text.startswith(prefix):
                return text
        raise TimeoutError("Firmware response deadline expired")

    def status():
        os.write(fd, b"status\n")
        text = until("MG_GIGA STATUS ")
        d = dict(item.split("=", 1) for item in text.split()[2:] if "=" in item)
        if d.get("board") != "arduino-giga-r1" or d.get("sdk_renderer") != "1":
            raise RuntimeError("Expected GIGA renderer firmware was not identified")
        return d

    try:
        before = status()
        header = "asset %d %d %d %d\n" % (args.width,args.height,len(data),zlib.crc32(data))
        os.write(fd, header.encode("ascii"))
        until("MG_GIGA ASSET READY ")
        for offset in range(0,len(data),1024):
            chunk = data[offset:offset+1024]
            if os.write(fd,chunk) != len(chunk):
                raise RuntimeError("Incomplete USB write")
            sent = offset+len(chunk)
            if sent < len(data):
                ack = until("MG_GIGA ASSET ACK ")
                if int(ack.rsplit(" ",1)[1]) != sent:
                    raise RuntimeError("USB asset acknowledgement mismatch")
        committed = until("MG_GIGA ASSET COMMITTED ")
        if "development_sideload=1" not in committed or "sdk_synced=0" not in committed:
            raise RuntimeError("Unexpected asset provenance")
        after = status()
        if after.get("origin") != "development_sideload" or int(after["width"]) != args.width:
            raise RuntimeError("Asset publish readback failed")
        os.write(fd,b"frame.golden\n")
        response = until("MG_GIGA GOLDEN native_crc=")
        native_crc = int(response.split("=",1)[1])
        golden_match = None
        if args.golden:
            expected = json.loads(Path(args.golden).read_text())["native_crc"]
            golden_match = native_crc == expected
            if not golden_match:
                raise RuntimeError("Device framebuffer differs from the host SDK renderer")
        report = {"result":"PASS","asset_origin":"development_sideload","sdk_sync_verified":False,
                  "dimensions":[args.width,args.height],"transparency_plane":True,
                  "golden_framebuffer_match":golden_match,"native_crc":native_crc,
                  "firmware_readback":after,"before":before}
        Path(args.report).parent.mkdir(parents=True,exist_ok=True)
        Path(args.report).write_text(json.dumps(report,indent=2)+"\n")
        print(json.dumps(report,indent=2))
    finally:
        try:
            fcntl.ioctl(fd,termios.TIOCMBIC,struct.pack("I",termios.TIOCM_DTR))
        except OSError:
            pass
        os.close(fd)


if __name__ == "__main__":
    main()
