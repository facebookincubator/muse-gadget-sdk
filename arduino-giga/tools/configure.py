#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
"""Submit private Wi-Fi/SDK token over local USB, never echo their values."""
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
    ap.add_argument("--wifi-file",required=True)
    ap.add_argument("--sdk-token-file",required=True)
    ap.add_argument("--report",required=True)
    args=ap.parse_args()
    wifi=json.loads(Path(args.wifi_file).read_text())
    sdk=Path(args.sdk_token_file).read_text().strip()
    ssid=wifi["ssid"];password=wifi["password"];security=0 if wifi.get("security")=="open" else 2
    if not 1<=len(ssid.encode())<=32 or not sdk.startswith("mgst_") or len(sdk)>63:
        raise RuntimeError("Invalid private configuration format")
    if security==2 and not 8<=len(password)<=63:
        raise RuntimeError("Invalid WPA password length")
    packet=("config %d %d %s %s %s\n"%(security,int(time.time()),ssid.encode().hex(),password.encode().hex() if password else "-",sdk.encode().hex())).encode()
    fd=os.open(args.port,os.O_RDWR|os.O_NOCTTY|os.O_NONBLOCK)
    a=termios.tcgetattr(fd);a[0]=a[1]=a[3]=0;a[2]=termios.CLOCAL|termios.CREAD|termios.CS8
    a[4]=a[5]=termios.B115200;a[6][termios.VMIN]=a[6][termios.VTIME]=0
    termios.tcsetattr(fd,termios.TCSANOW,a);fcntl.ioctl(fd,termios.TIOCMBIS,struct.pack("I",termios.TIOCM_DTR))
    pending=b""
    def read(prefix,timeout=20):
        nonlocal pending
        deadline=time.monotonic()+timeout
        while time.monotonic()<deadline:
            while b"\n" in pending:
                line,pending=pending.split(b"\n",1);text=line.decode("utf-8",errors="replace").strip()
                if text.startswith("MG_GIGA ERROR"):
                    raise RuntimeError(text)
                if text.startswith(prefix):return text
            ready,_,_=select.select([fd],[],[],max(0,deadline-time.monotonic()))
            if ready:pending+=os.read(fd,4096)
        raise TimeoutError("No expected configuration response")
    try:
        os.write(fd,b"status\n");text=read("MG_GIGA STATUS ")
        fields=dict(x.split("=",1) for x in text.split()[2:] if "=" in x)
        if fields.get("board")!="arduino-giga-r1" or fields.get("config_unknown")=="1":
            raise RuntimeError("GIGA user storage is unavailable; no credentials submitted")
        if os.write(fd,packet)!=len(packet):raise RuntimeError("Incomplete local USB configuration write")
        del packet,sdk,ssid,password,wifi
        read("MG_GIGA CONFIG committed=1")
        os.write(fd,b"status\n");text=read("MG_GIGA STATUS ")
        fields=dict(x.split("=",1) for x in text.split()[2:] if "=" in x)
        result={"configuration_committed":True,"credentials_logged":False,"firmware_status":fields}
        Path(args.report).write_text(json.dumps(result,indent=2)+"\n")
        print(json.dumps(result,indent=2))
    finally:
        try:fcntl.ioctl(fd,termios.TIOCMBIC,struct.pack("I",termios.TIOCM_DTR))
        except OSError:pass
        os.close(fd)


if __name__=="__main__":main()
