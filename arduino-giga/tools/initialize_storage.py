#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
"""Private partition-3 backup, then explicitly authorized bounded initialization."""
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
    ap=argparse.ArgumentParser()
    ap.add_argument("--port",default="/dev/cu.usbmodem1101")
    ap.add_argument("--baseline",type=Path,required=True)
    ap.add_argument("--backup",type=Path,required=True)
    ap.add_argument("--report",type=Path,required=True)
    ap.add_argument("--initialize",action="store_true",help="Requires owner authorization; erases only partition 3")
    args=ap.parse_args()
    if not args.initialize: raise RuntimeError("Explicit initialization authorization required")
    baseline=json.loads(args.baseline.read_text())["samples"][-1]
    fd=os.open(args.port,os.O_RDWR|os.O_NOCTTY|os.O_NONBLOCK)
    a=termios.tcgetattr(fd);a[0]=a[1]=a[3]=0;a[2]=termios.CLOCAL|termios.CREAD|termios.CS8
    a[4]=a[5]=termios.B115200;a[6][termios.VMIN]=a[6][termios.VTIME]=0
    termios.tcsetattr(fd,termios.TCSANOW,a);fcntl.ioctl(fd,termios.TIOCMBIS,struct.pack("I",termios.TIOCM_DTR))
    pending=b""
    def receive(n=None,prefix=None,timeout=30):
        nonlocal pending
        deadline=time.monotonic()+timeout
        while time.monotonic()<deadline:
            if n is not None and len(pending)>=n:
                result,pending=pending[:n],pending[n:];return result
            if n is None:
                while b"\n" in pending:
                    raw,pending=pending.split(b"\n",1);text=raw.decode("utf-8",errors="replace").strip()
                    if text.startswith("MG_GIGA ERROR"):raise RuntimeError(text)
                    if text.startswith(prefix):return text
            r,_,_=select.select([fd],[],[],max(0,deadline-time.monotonic()))
            if r:pending+=os.read(fd,4096)
        raise TimeoutError("Maintenance response timed out; do not repeat a write without reconciliation")
    def send(command):
        data=(command+"\n").encode()
        if os.write(fd,data)!=len(data):raise RuntimeError("Short USB command write")
    def fields(text):return dict(s.split("=",1) for s in text.split() if "=" in s)
    try:
        send("status");status=fields(receive(prefix="MG_GIGA MAINTENANCE "))
        assert status["ready"]=="1" and status["user_bytes"]=="131072" and status["initialized"]=="0", "Maintenance layout guard failed"
        for k in ("bootloader_crc","wifi_partition_crc"):
            assert status[k]==baseline[k],"Protected region changed before initialization"
        send("dump");header=fields(receive(prefix="MG_GIGA BACKUP BEGIN "))
        assert header["bytes"]=="131072" and header["crc"]==status["user_crc"],"Unexpected backup framing"
        raw=receive(n=131072);receive(prefix="MG_GIGA BACKUP END")
        assert zlib.crc32(raw)==int(header["crc"]),"Backup CRC mismatch; initialization not sent"
        args.backup.parent.mkdir(parents=True,exist_ok=True)
        backup_fd=os.open(str(args.backup),os.O_WRONLY|os.O_CREAT|os.O_EXCL,0o600)
        with os.fdopen(backup_fd,"wb") as stream:
            stream.write(raw);stream.flush();os.fsync(stream.fileno())
        assert args.backup.read_bytes()==raw,"Private backup readback mismatch"
        del raw
        send("initialize %s %s %s"%(status["user_crc"],status["bootloader_crc"],status["wifi_partition_crc"]))
        final=fields(receive(prefix="MG_GIGA INITIALIZED ",timeout=60))
        result={"user_partition_bytes":131072,"private_backup_verified":True,"initialization_sent":True,
                "initialized":final["ok"]=="1","filesystem_rc":int(final["filesystem_rc"]),
                "protected_regions_unchanged":final["protected_unchanged"]=="1","mbr_repartitioned":False,
                "backup_published":False}
        args.report.write_text(json.dumps(result,indent=2)+"\n")
        print(json.dumps(result,indent=2))
        if not result["initialized"]:raise RuntimeError("User filesystem initialization did not complete")
    finally:
        try:fcntl.ioctl(fd,termios.TIOCMBIC,struct.pack("I",termios.TIOCM_DTR))
        except OSError:pass
        os.close(fd)


if __name__=="__main__":main()
