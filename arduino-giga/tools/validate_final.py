#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
"""Final GIGA hardware checks using firmware-pushed, redacted USB telemetry.

Never submits credentials, side-loads an image, confirms pairing, or unpairs.
The soak consumes a pushed stream; it does not sleep and re-query the board.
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


class SerialChannel:
    def __init__(self, port):
        self.fd=os.open(port,os.O_RDWR|os.O_NOCTTY|os.O_NONBLOCK)
        a=termios.tcgetattr(self.fd)
        a[0]=a[1]=a[3]=0
        a[2]=termios.CLOCAL|termios.CREAD|termios.CS8
        a[4]=a[5]=termios.B115200
        a[6][termios.VMIN]=a[6][termios.VTIME]=0
        termios.tcsetattr(self.fd,termios.TCSANOW,a)
        fcntl.ioctl(self.fd,termios.TIOCMBIS,struct.pack("I",termios.TIOCM_DTR))
        self.pending=b""
        self.status={}
        self.samples=0
        self.diagnostics=[]

    def close(self):
        if self.fd is None:return
        try:fcntl.ioctl(self.fd,termios.TIOCMBIC,struct.pack("I",termios.TIOCM_DTR))
        except OSError:pass
        os.close(self.fd);self.fd=None

    def send(self, command):
        packet=(command+"\n").encode()
        if os.write(self.fd,packet)!=len(packet):raise RuntimeError("Short USB command write")

    def next(self, deadline):
        while time.monotonic()<deadline:
            while b"\n" in self.pending:
                raw,self.pending=self.pending.split(b"\n",1)
                if not raw.startswith(b"MG_GIGA "):continue
                text=raw.decode("utf-8",errors="replace").strip()
                words=text.split()
                if len(words)<2:continue
                fields=dict(v.split("=",1) for v in words[2:] if "=" in v)
                if words[1]=="STATUS":
                    if fields.get("board")!="arduino-giga-r1":raise RuntimeError("Unexpected USB target")
                    self.status=fields;self.samples+=1
                elif words[1] in ("MEMORY_SPARE","REFRESH","RECONNECT","ERROR"):
                    self.diagnostics.append({"kind":words[1],"fields":fields})
                    self.diagnostics=self.diagnostics[-12:]
                return words[1],fields,text
            ready,_,_=select.select([self.fd],[],[],max(0,deadline-time.monotonic()))
            if not ready:break
            chunk=os.read(self.fd,8192)
            if not chunk:raise RuntimeError("USB telemetry disconnected")
            self.pending+=chunk
            if len(self.pending)>32768:raise RuntimeError("Overlong USB telemetry line")
        raise TimeoutError("Firmware-pushed telemetry stopped")

    def wait_status(self, predicate, seconds=30):
        deadline=time.monotonic()+seconds
        while time.monotonic()<deadline:
            kind,fields,_=self.next(deadline)
            if kind=="STATUS" and predicate(fields):return fields
        raise TimeoutError("Expected firmware status did not arrive")

    def response(self, kind, seconds=30):
        deadline=time.monotonic()+seconds
        while time.monotonic()<deadline:
            got,fields,text=self.next(deadline)
            if got==kind:return fields,text
        raise TimeoutError("Expected diagnostic response did not arrive")


def synced(s):
    return all(s.get(k)=="1" for k in ("paired","sdk_link","registered","wifi","avatar_published")) and \
        s.get("origin")=="sdk_synced" and s.get("avatar_sync") in ("updated","up_to_date")


def number(s,key):return int(s.get(key,"0"))


def check_status(s, baseline):
    if s.get("paired")!="1" or s.get("user_fs")!="mounted" or s.get("config_unknown")!="0":
        raise RuntimeError("Saved pairing/configuration not restored")
    for key in ("bootloader_crc","wifi_partition_crc"):
        if s.get(key)!=baseline.get(key):raise RuntimeError("Protected-region fingerprint changed")
    if number(s,"sdram_arena")!=5767168 or number(s,"sdram_free")<1048576:
        raise RuntimeError("SDRAM arena or decoder reserve failed")
    if number(s,"heap_free")<65536 or number(s,"heap_fail")!=0:
        raise RuntimeError("Internal TLS heap headroom failed")
    if number(s,"worker_stack_peak")>=number(s,"worker_stack"):
        raise RuntimeError("Network worker stack exhausted")
    if number(s,"console_stack_peak")>=number(s,"console_stack_size"):
        raise RuntimeError("Console transmitter stack exhausted")
    if number(s,"frame_too_large") or number(s,"avatar_fail"):
        raise RuntimeError("Avatar or receive-frame failure recorded")


def run_checks(channel, port, baseline):
    channel.send("status")
    first=channel.wait_status(synced,180)
    check_status(first,baseline)
    checks={"pairing_restored":True,"authenticated_avatar_restored":True,
            "protected_regions_unchanged":True,"decoder_reserve_preserved":True}
    channel.send("memory.spare")
    spare={};spare_deadline=time.monotonic()+30
    while time.monotonic()<spare_deadline:
        kind,fields,_=channel.next(spare_deadline)
        if kind=="MEMORY_SPARE" and "freed" in fields:
            spare=fields;break
    if spare.get("allocated")!="1" or spare.get("freed")!="1" or spare.get("bytes")!="262144":
        raise RuntimeError("External SDRAM 256 KiB headroom probe failed")
    checks["external_sdram_probe_bytes"]=262144
    checks["external_sdram_probe_freed"]=True
    for command in ("config validation_disabled","asset 1 1 3 0"):
        channel.send(command)
        _,text=channel.response("ERROR")
        if text!="MG_GIGA ERROR bench_only":raise RuntimeError("Release accepted a bench-only command")
    checks["bench_commands_refused"]=True
    modes=[]
    for mode in ("thinking","listening","speaking","idle"):
        frames=number(channel.status,"frames")
        channel.send("face="+mode)
        current=channel.wait_status(lambda s:s.get("display_mode")==mode and number(s,"frames")>frames)
        check_status(current,baseline);modes.append(mode)
    checks["render_modes_verified"]=modes
    before=channel.status.copy();completions=number(before,"avatar_ok")
    channel.send("avatar.refresh")
    reply,_=channel.response("REFRESH")
    if reply.get("queued")!="1":raise RuntimeError("Authenticated refresh was not queued")
    refreshed=channel.wait_status(lambda s:synced(s) and number(s,"avatar_ok")>completions)
    if refreshed.get("avatar_sync")!="up_to_date" or number(refreshed,"avatar_file_bytes")!=0:
        raise RuntimeError("Unchanged avatar was unnecessarily re-downloaded")
    checks["identity_only_refresh_verified"]=True
    checks["refresh_retained_content_epoch"]=refreshed.get("content_epoch")==before.get("content_epoch")
    sessions=number(refreshed,"sessions")
    channel.send("link.reconnect")
    reply,_=channel.response("RECONNECT")
    if reply.get("queued")!="1":raise RuntimeError("Local Link reconnect was not queued")
    recovered=channel.wait_status(lambda s:synced(s) and number(s,"sessions")>sessions,90)
    check_status(recovered,baseline)
    checks["link_reconnected_without_repairing"]=True
    checks["reconnect_retained_content_epoch"]=recovered.get("content_epoch")==refreshed.get("content_epoch")
    frames=number(recovered,"frames")
    channel.close()
    channel.__init__(port)
    channel.send("status")
    last=channel.wait_status(lambda s:synced(s) and number(s,"frames")>frames,30)
    check_status(last,baseline)
    checks["usb_close_reopen_without_reset"]=True
    return channel,{"passed":True,"checks":checks,"first_status":first,"last_status":last}


def run_soak(channel, baseline, seconds, periodic):
    channel.send("status")
    first=channel.wait_status(synced,180)
    check_status(first,baseline)
    started=time.monotonic();end=started+seconds
    samples=0;last=first;max_gap=0.0;last_sample=started;last_frame_advance=started
    minimum={k:number(first,k) for k in ("heap_free","sdram_free","sdram_largest")}
    maximum={k:number(first,k) for k in ("heap_used","heap_peak","sdram_peak","worker_stack_peak","console_stack_peak")}
    recoveries=[];outage=None
    # A server control-stream reset is a supported reconnect path. It must
    # recover promptly, retain the authenticated image and keep rendering.
    recoverable={"control_reset","control_ended","peer_closed"}
    while time.monotonic()<end:
        try:kind,s,_=channel.next(min(end,last_sample+12))
        except TimeoutError:
            if time.monotonic()>=end:break
            raise
        if kind!="STATUS":continue
        now=time.monotonic();max_gap=max(max_gap,now-last_sample);last_sample=now
        check_status(s,baseline)
        if s.get("avatar_published")!="1" or s.get("origin")!="sdk_synced":
            raise RuntimeError("Authenticated avatar disappeared during soak")
        if s.get("content_epoch")!=first.get("content_epoch") or s.get("binding")!=first.get("binding"):
            raise RuntimeError("Avatar content or owner binding changed during soak")
        online=all(s.get(k)=="1" for k in ("sdk_link","registered","wifi"))
        if not online:
            reason=s.get("last_close")
            if reason not in recoverable:raise RuntimeError("Unexpected connection failure during soak: "+str(reason))
            if outage is None:outage={"start_s":round(now-started,3),"reason":reason,"started":now}
            if now-outage["started"]>60:raise RuntimeError("Control-stream recovery exceeded 60 seconds")
        elif outage is not None:
            recovery_s=now-outage["started"]
            if recovery_s>60:raise RuntimeError("Control-stream recovery exceeded 60 seconds")
            recovery={"start_s":outage["start_s"],"reason":outage["reason"],"recovery_s":round(recovery_s,3)}
            recoveries.append(recovery);outage=None
            if len(recoveries)>2:raise RuntimeError("Too many reconnects during soak")
        if number(s,"uptime_ms")<number(last,"uptime_ms") or number(s,"frames")<number(last,"frames"):
            raise RuntimeError("Runtime reset during soak")
        if number(s,"frames")>number(last,"frames"):last_frame_advance=now
        if now-last_frame_advance>5:raise RuntimeError("Display frames stopped during soak")
        for k in minimum:minimum[k]=min(minimum[k],number(s,k))
        for k in maximum:maximum[k]=max(maximum[k],number(s,k))
        samples+=1;last=s
    if outage is not None or not synced(last):raise RuntimeError("Soak ended before session recovery")
    if number(last,"sessions")-number(first,"sessions")>2 or number(last,"reconnects")-number(first,"reconnects")>2:
        raise RuntimeError("Too many reconnects during soak")
    if samples<seconds//3 or number(last,"frames")<=number(first,"frames"):
        raise RuntimeError("Too few advancing telemetry samples")
    refresh_count=number(last,"avatar_ok")-number(first,"avatar_ok")
    if periodic and (refresh_count<1 or last.get("avatar_sync")!="up_to_date" or number(last,"avatar_file_bytes")!=0):
        raise RuntimeError("Automatic identity-only avatar revalidation was not observed")
    # The SDK application heartbeat is immediate after registration, then
    # daily (noise_control.h), not a minute-scale WebSocket keepalive.
    if number(last,"heartbeats")<1:raise RuntimeError("No registration heartbeat was sent")
    return {"passed":True,"duration_s":round(time.monotonic()-started,1),"status_samples":samples,
            "frames_advanced":number(last,"frames")-number(first,"frames"),"max_status_gap_s":round(max_gap,3),
            "automatic_identity_revalidations":refresh_count,"application_heartbeats_total":number(last,"heartbeats"),
            "application_heartbeat_interval_ms":86400000,"control_stream_recoveries":recoveries,
            "refresh_trigger_coverage":"scheduled timer or earlier session revalidation; exact timer covered by native tests",
            "minimum_memory":minimum,"maximum_usage":maximum,"first_status":first,"last_status":last}


def main():
    ap=argparse.ArgumentParser()
    ap.add_argument("--mode",choices=("checks","soak"),required=True)
    ap.add_argument("--port",default="/dev/cu.usbmodem1101")
    ap.add_argument("--baseline",type=Path,required=True)
    ap.add_argument("--report",type=Path,required=True)
    ap.add_argument("--seconds",type=int,default=960)
    ap.add_argument("--periodic-refresh",action="store_true",help="Require automatic identity revalidation from the timer or an earlier new-session check")
    args=ap.parse_args()
    if not 10<=args.seconds<=1800:raise ValueError("Soak must be bounded to 10..1800 s")
    baseline=json.loads(args.baseline.read_text())["status"]
    channel=SerialChannel(args.port)
    try:
        if args.mode=="checks":channel,result=run_checks(channel,args.port,baseline)
        else:result=run_soak(channel,baseline,args.seconds,args.periodic_refresh)
        result["development_sideload_used"]=False
        result["confirmation_simulated"]=False
        result["credentials_submitted"]=False
        args.report.write_text(json.dumps(result,indent=2)+"\n")
        public={k:v for k,v in result.items() if k not in ("first_status","last_status")}
        print(json.dumps(public,indent=2))
    except Exception as error:
        args.report.write_text(json.dumps({"passed":False,"error":str(error),"last_status":channel.status,"diagnostics":channel.diagnostics},indent=2)+"\n")
        raise
    finally:channel.close()


if __name__=="__main__":main()
