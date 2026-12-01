#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
"""Prepare a new isolated Arduino_AdvancedAnalog 1.5.0 with secure ADC stop.

The public library's normal DMA/IRQ path is unchanged. Its stop aborts DMA,
quiesces/clears the IRQ, zeroes and cache-cleans all pool buffers before free.
The existing core and installed library are never edited. Pass the resulting
library to build.sh as GIGA_ADC_LIBRARY; its include path is verified there.
"""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
from setup_ble import safe_extract_zip

PINNED_SHA256="a09c36626764a205e1ca21ee30d0d67c8fdb7f34e50a0a0e58cc6c1e50304a9d"
TOP="Arduino_AdvancedAnalog-1.5.0"
PATCH=Path(__file__).resolve().parents[1]/"patches"/"arduino-advancedanalog-1.5.0-secure-stop.patch"

def main():
    ap=argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--archive",type=Path,required=True)
    ap.add_argument("--destination",type=Path,required=True,help="new directory; library lands below it")
    ap.add_argument("--original",type=Path,help="existing library to prove unchanged (read-only)")
    args=ap.parse_args()
    digest=hashlib.sha256(args.archive.read_bytes()).hexdigest()
    if digest!=PINNED_SHA256:raise RuntimeError("AdvancedAnalog archive checksum mismatch")
    before=None
    if args.original:before=hashlib.sha256((args.original/"src/AdvancedADC.cpp").read_bytes()).hexdigest()
    if args.destination.exists() and any(args.destination.iterdir()):raise RuntimeError("Destination is not empty")
    lib=args.destination.resolve()/"Arduino_AdvancedAnalog"
    safe_extract_zip(args.archive,lib,top=TOP)
    subprocess.run(["patch","-p1","--batch","--forward","--no-backup-if-mismatch","-i",str(PATCH)],cwd=lib,check=True,stdout=subprocess.DEVNULL)
    source=(lib/"src/AdvancedADC.cpp").read_text()
    for marker in ("secure_wipe", "HAL_NVIC_ClearPendingIRQ", "DMA_BUFFER_READ", "DMA_BUFFER_WRITE"):
        if marker not in source:raise RuntimeError("Secure-stop patch marker missing: "+marker)
    result={"library":str(lib),"archive_sha256":digest,"patch":PATCH.name,
            "patched_adc_sha256":hashlib.sha256(source.encode()).hexdigest()}
    if args.original:
        result["original_unchanged"]=before==hashlib.sha256((args.original/"src/AdvancedADC.cpp").read_bytes()).hexdigest()
        if not result["original_unchanged"]:raise RuntimeError("Original ADC source changed")
    print(json.dumps(result,indent=2))
if __name__=="__main__":main()
