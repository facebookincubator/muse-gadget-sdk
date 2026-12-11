#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
"""Listen to firmware-pushed status/pairing diagnostics; never confirms pairing."""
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
    ap.add_argument("--report",type=Path,required=True);ap.add_argument("--seconds",type=int,default=1200)
    args=ap.parse_args()
    if not 1<=args.seconds<=1800:raise ValueError("Maximum 30-minute capture")
    fd=os.open(args.port,os.O_RDWR|os.O_NOCTTY|os.O_NONBLOCK)
    a=termios.tcgetattr(fd);a[0]=a[1]=a[3]=0;a[2]=termios.CLOCAL|termios.CREAD|termios.CS8
    a[4]=a[5]=termios.B115200;a[6][termios.VMIN]=a[6][termios.VTIME]=0
    termios.tcsetattr(fd,termios.TCSANOW,a);fcntl.ioctl(fd,termios.TIOCMBIS,struct.pack("I",termios.TIOCM_DTR))
    pending=b"";status={};pairing={};traces=[];events=[];previous=None;success=False
    start=time.monotonic();deadline=start+args.seconds
    # Firmware sources emit only numeric counts/static stage names on these
    # two prefixes; no payload, key, address, token, URL or personal image.
    def save():
        value={"sdk_avatar_sync_verified":success,"elapsed_s":round(time.monotonic()-start,1),
               "status":status,"pairing":pairing,"traces":traces[-40:],"transitions":events[-100:],
               "development_sideload_used":False,"physical_confirmation_simulated":False}
        temp=args.report.with_suffix(args.report.suffix+".tmp")
        temp.write_text(json.dumps(value,indent=2)+"\n");os.replace(temp,args.report)
        return value
    try:
        while time.monotonic()<deadline and not success:
            r,_,_=select.select([fd],[],[],max(0,deadline-time.monotonic()))
            if not r:break
            chunk=os.read(fd,4096)
            if not chunk:raise OSError("USB stream disconnected")
            pending+=chunk
            if len(pending)>16384:raise RuntimeError("Overlong diagnostic line")
            while b"\n" in pending:
                raw,pending=pending.split(b"\n",1)
                if raw.startswith(b"MG_GIGA PAIRTRACE "):
                    fields=dict(v.split("=",1) for v in raw.decode(errors="replace").split()[2:] if "=" in v)
                    traces.append(fields);traces=traces[-40:];save();continue
                if not raw.startswith((b"MG_GIGA STATUS ",b"MG_GIGA PAIRING ")):continue
                fields=dict(v.split("=",1) for v in raw.decode(errors="replace").split()[2:] if "=" in v)
                if raw.startswith(b"MG_GIGA STATUS "):
                    if fields.get("board")!="arduino-giga-r1":raise RuntimeError("Unexpected board")
                    status=fields
                else:pairing=fields
                state=tuple(status.get(k) for k in ("paired","net","net_reason","registered","avatar_sync","origin"))+tuple(pairing.get(k) for k in ("stage","linked","armed","conn","disc","rx","tx_fail","tx_cut","disc_req"))
                if state!=previous:
                    events.append({"elapsed_s":round(time.monotonic()-start,1),"status":status,"pairing":pairing})
                    events=events[-100:];previous=state
                success=(status.get("paired")=="1" and status.get("sdk_link")=="1" and status.get("registered")=="1" and
                         status.get("avatar_published")=="1" and status.get("origin")=="sdk_synced" and
                         status.get("avatar_sync") in ("updated","up_to_date"))
                save()
        final=save();print(json.dumps(final,indent=2))
    finally:
        try:fcntl.ioctl(fd,termios.TIOCMBIC,struct.pack("I",termios.TIOCM_DTR))
        except OSError:pass
        os.close(fd)


if __name__=="__main__":main()
