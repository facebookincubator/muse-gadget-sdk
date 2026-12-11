#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
"""Read-only USB/TLS-root diagnostics; no network, secrets or formatting."""
import argparse
import fcntl
import json
import os
from pathlib import Path
import select
import struct
import termios
import time


def main():
    ap=argparse.ArgumentParser();ap.add_argument("--port",default="/dev/cu.usbmodem1101")
    ap.add_argument("--report",type=Path,required=True);args=ap.parse_args()
    fd=os.open(args.port,os.O_RDWR|os.O_NOCTTY|os.O_NONBLOCK)
    a=termios.tcgetattr(fd);a[0]=a[1]=a[3]=0;a[2]=termios.CLOCAL|termios.CREAD|termios.CS8
    a[4]=a[5]=termios.B115200;a[6][termios.VMIN]=a[6][termios.VTIME]=0
    termios.tcsetattr(fd,termios.TCSANOW,a);fcntl.ioctl(fd,termios.TIOCMBIS,struct.pack("I",termios.TIOCM_DTR));pending=b""
    def receive(prefix,seconds=30):
        nonlocal pending
        deadline=time.monotonic()+seconds
        while time.monotonic()<deadline:
            while b"\n" in pending:
                raw,pending=pending.split(b"\n",1)
                if raw.startswith(prefix.encode()):
                    return dict(v.split("=",1) for v in raw.decode(errors="replace").split() if "=" in v)
                if raw.startswith(b"MG_GIGA ERROR"):raise RuntimeError(raw.decode(errors="replace"))
            r,_,_=select.select([fd],[],[],max(0,deadline-time.monotonic()))
            if r:pending+=os.read(fd,4096)
        raise TimeoutError("No expected GIGA diagnostic response")
    try:
        os.write(fd,b"status\n");before=receive("MG_GIGA STATUS ")
        assert before["board"]=="arduino-giga-r1" and before["user_fs"]=="mounted" and before["config_unknown"]=="0", "Expected mounted, configured GIGA runtime"
        os.write(fd,b"tls.trust\n");trust=receive("MG_GIGA TLS_TRUST ")
        result={"status_before":before,"tls_trust":trust,"network_request_made":False}
        args.report.write_text(json.dumps(result,indent=2)+"\n");print(json.dumps(result,indent=2))
        assert trust["ready"]=="1" and int(trust["free_after"])>=65536,"TLS trust/heap gate failed"
    finally:
        try:fcntl.ioctl(fd,termios.TIOCMBIC,struct.pack("I",termios.TIOCM_DTR))
        except OSError:pass
        os.close(fd)


if __name__=="__main__":main()
