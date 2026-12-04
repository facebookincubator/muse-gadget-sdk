#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
"""Listen to firmware-pushed USB status until real SDK avatar sync completes.
No polling commands, enrollment, confirmation simulation or private asset reads.
"""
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
    ap=argparse.ArgumentParser()
    ap.add_argument("--port",default="/dev/cu.usbmodem1101")
    ap.add_argument("--report",type=Path,required=True)
    ap.add_argument("--seconds",type=int,default=1200)
    args=ap.parse_args()
    if not 1<=args.seconds<=1800:raise ValueError("Bound the validation to at most 30 minutes")
    fd=os.open(args.port,os.O_RDWR|os.O_NOCTTY|os.O_NONBLOCK)
    a=termios.tcgetattr(fd);a[0]=a[1]=a[3]=0;a[2]=termios.CLOCAL|termios.CREAD|termios.CS8
    a[4]=a[5]=termios.B115200;a[6][termios.VMIN]=a[6][termios.VTIME]=0
    termios.tcsetattr(fd,termios.TCSANOW,a);fcntl.ioctl(fd,termios.TIOCMBIS,struct.pack("I",termios.TIOCM_DTR))
    pending=b"";last={};events=[];previous=None;success=False
    keys={"board","sdk_renderer","sdk_pairing","paired","config_unknown","user_fs","sdk_link","registered","net",
          "net_reason","wifi","last_close","avatar_sync","avatar_phase","avatar_ok","avatar_fail","avatar_http",
          "avatar_bytes","avatar_published","avatar_decode","origin","width","height","frames","render_us",
          "sdram_free","sdram_largest","sdram_peak","bootloader_crc","wifi_partition_crc","user_partition_bytes",
          "heap_free","heap_used","heap_peak","heap_fail","ca_ready","ca_roots","ca_failed","ca_rc","ca_heap",
          "ca_free_after","tls_free_min","tls_refused","tls_error","worker_stack","worker_stack_peak","control_busy","control_closed"}
    start=time.monotonic();deadline=start+args.seconds
    try:
        # From here every sample is pushed by the running firmware; no sleep/poll.
        while time.monotonic()<deadline and not success:
            r,_,_=select.select([fd],[],[],max(0,deadline-time.monotonic()))
            if not r:break
            chunk=os.read(fd,4096)
            if not chunk:raise OSError("USB status stream disconnected")
            pending+=chunk
            if len(pending)>16384:raise RuntimeError("Overlong USB status stream line")
            while b"\n" in pending:
                raw,pending=pending.split(b"\n",1)
                if not raw.startswith(b"MG_GIGA STATUS "):continue
                f=dict(x.split("=",1) for x in raw.decode(errors="replace").split()[2:] if "=" in x)
                if f.get("board")!="arduino-giga-r1":raise RuntimeError("Unexpected USB target")
                last={k:v for k,v in f.items() if k in keys}
                state=tuple(last.get(k) for k in ("paired","net","net_reason","registered","avatar_sync","avatar_phase","origin"))
                if state!=previous:
                    events.append({"elapsed_s":round(time.monotonic()-start,1),"status":last})
                    events=events[-100:];previous=state
                success=(last.get("paired")=="1" and last.get("sdk_link")=="1" and last.get("registered")=="1" and
                         last.get("avatar_published")=="1" and last.get("origin")=="sdk_synced" and
                         last.get("avatar_sync") in ("updated","up_to_date"))
        result={"sdk_avatar_sync_verified":success,"elapsed_s":round(time.monotonic()-start,1),
                "development_sideload_used":False,"last_status":last,"transitions":events}
        args.report.write_text(json.dumps(result,indent=2)+"\n")
        print(json.dumps(result,indent=2))
    finally:
        try:fcntl.ioctl(fd,termios.TIOCMBIC,struct.pack("I",termios.TIOCM_DTR))
        except OSError:pass
        os.close(fd)


if __name__=="__main__":main()
