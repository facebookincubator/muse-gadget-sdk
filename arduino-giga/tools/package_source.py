#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
"""Package the new GIGA target from Git's explicit file list, never a workspace scan.

Only public target source and synthetic fixtures are included. Optional firmware
must be an application-only build that contains no local credentials. Private
configuration, images, NVS and partition backups are always outside this package.
"""
import argparse
import hashlib
import json
from pathlib import Path, PurePosixPath
import subprocess
import zipfile

SOURCE_SUFFIXES={".h",".hpp",".c",".cpp",".ino",".sh",".py",".swift",".plist",".md",".txt",".patch",".diff",".supp",".properties"}
SOURCE_NAMES={"LICENSE","COPYING","PATENTS","AUTHORS",".gitignore"}
SYNTHETIC_FIXTURES={"arduino-giga/tests/avatar/fixtures/noise_120x80.webp",
                    "arduino-giga/tests/avatar/fixtures/white_bg_96.webp"}
PUBLIC_ASSET_HASHES={
    "arduino-giga/third_party/tls/cacert.pem":"427c064216761a1e72a8b30f0d954d08cb6e4435a82091fb865afd20c8497285",
    "arduino-giga/tests/avatar/fixtures/noise_120x80.webp":"c1db1fd1ff2feeb9a61fa95637f23263b797fdc6dc600e9092a3aa9743b6455f",
    "arduino-giga/tests/avatar/fixtures/white_bg_96.webp":"90ff1d0f6fd32b2643f04f99618831ad1b15f6f70d6d62adfbfb8e4be1fa2704",
    "arduino-giga/tests/voice/fixtures/A_reference_answer_main_chat.ndjson":"13101036fc55da1ffd94c33a6056aa7440739a0ec2bd6cd38fee897c6e1c69a6",
    "arduino-giga/tests/voice/fixtures/B_big_canonical_row_short_text.ndjson":"eccc8f41e4a78655969d0598a14f2cd72d1177bca8742cac47ec986e6b1d4730",
    "arduino-giga/tests/voice/fixtures/C_big_canonical_row_transcript_only.ndjson":"dca07400c7bdeaec258f75b99a12d4dd16e2e8c63347d3cdcb4570cdd4a121fd",
    "arduino-giga/tests/voice/fixtures/D_huge_unrelated_rows.ndjson":"bc3e8fb898c676634771ad733e946e80536ce84805ccec0738a48076910beb68",
    "arduino-giga/tests/voice/fixtures/E_window_closed_by_other_user_message.ndjson":"98ddfc80d1e48c8133c07dd53a014d7803e6d2dc10d039f9a39c31a8b86960be",
    "arduino-giga/tests/voice/fixtures/F_other_chat.ndjson":"34133b729c2c6d9cd10335833d17ec4397977f40f3f70d43ba0bfbfe91338087",
    "arduino-giga/tests/voice/fixtures/G_escapes_and_utf8.ndjson":"50e1deaf711fa035972241104213945f7c33bb498bfdbf2db9d09a05c216b0c3",
}


def main():
    ap=argparse.ArgumentParser()
    ap.add_argument("--out",type=Path,required=True)
    ap.add_argument("--firmware",type=Path)
    ap.add_argument("--evidence",type=Path)
    ap.add_argument("--private-connectivity",type=Path,help="Local JSON for a non-logging secret exclusion check; never included")
    ap.add_argument("--private-sdk-token",type=Path,help="Local token for a non-logging exclusion check; never included")
    args=ap.parse_args()
    root=Path(__file__).resolve().parents[2]
    listed=subprocess.check_output(["git","ls-files","--cached","--others","--exclude-standard","-z","--","arduino-giga"],cwd=root)
    names=sorted(set(x.decode() for x in listed.split(b"\0") if x))
    if not names:raise RuntimeError("No explicitly enumerated GIGA source files")
    entries={}
    for name in names:
        path=PurePosixPath(name)
        if path.is_absolute() or ".." in path.parts or path.parts[0]!="arduino-giga" or str(path)!=name or "\\" in name or any(ord(c)<32 for c in name):
            raise RuntimeError("Non-target or non-canonical source path refused")
        if any(p in {".private",".claude",".vscode",".idea","__pycache__","build"} or p.startswith("build-") for p in path.parts):
            raise RuntimeError("Private/editor/build entry refused")
        if path.suffix not in SOURCE_SUFFIXES and path.name not in SOURCE_NAMES and name not in SYNTHETIC_FIXTURES and name not in PUBLIC_ASSET_HASHES:
            raise RuntimeError("Unexpected non-source file: "+name)
        p=root/name
        if p.is_symlink() or not p.is_file():raise RuntimeError("Source symlink/non-file refused: "+name)
        try:resolved=p.resolve().relative_to(root)
        except ValueError:raise RuntimeError("Source path escapes the repository")
        if any(part in {".private",".claude",".vscode",".idea"} for part in resolved.parts):
            raise RuntimeError("Source path resolves into private/editor data")
        entries[name]=p.read_bytes()
        if name in PUBLIC_ASSET_HASHES and hashlib.sha256(entries[name]).hexdigest()!=PUBLIC_ASSET_HASHES[name]:
            raise RuntimeError("Pinned public asset checksum mismatch: "+name)
    if args.firmware:
        if args.firmware.suffix!=".bin" or not args.firmware.is_file():raise RuntimeError("Expected application .bin")
        image=args.firmware.read_bytes()
        if not 8<=len(image)<=0x08200000-0x08040000:raise RuntimeError("Application image bounds failed")
        stack=int.from_bytes(image[:4],"little")
        reset=int.from_bytes(image[4:8],"little")
        stack_ok=(0x20000000<stack<=0x20020000 or 0x24000000<stack<=0x24080000 or 0x30000000<stack<=0x30080000)
        if not stack_ok or not (reset&1) or not 0x08040000<=(reset&~1)<0x08040000+len(image):
            raise RuntimeError("Expected Cortex-M7 application vectors, not a data/partition backup")
        config=args.firmware.parent/"build-configuration.txt"
        if not config.exists() or "variant=release" not in config.read_text() or "bench_console=0" not in config.read_text():
            raise RuntimeError("Only bench-disabled release firmware may be packaged")
        entries["firmware/GigaMuse.ino.bin"]=image
        entries["firmware/build-configuration.txt"]=config.read_bytes()
    if args.evidence:
        evidence=json.loads(args.evidence.read_text())
        # Only a deliberately authored, public-safe validation summary belongs here.
        forbidden={"ssid","password","sdktoken","accesstoken","refreshtoken","proofkey","apikey",
                   "deviceid","nodeid","mac","sessionid","avatarurl","avatarrevision","traces","pixels","private","secrets"}
        def check(value):
            if isinstance(value,dict):
                normalized={str(k).lower().replace("_","").replace("-","") for k in value}
                if forbidden.intersection(normalized):raise RuntimeError("Sensitive evidence field refused")
                for v in value.values():check(v)
            elif isinstance(value,list):
                for v in value:check(v)
        check(evidence)
        entries["validation/summary.json"]=json.dumps(evidence,indent=2,sort_keys=True).encode()+b"\n"
    secrets=[]
    if args.private_connectivity:
        private=json.loads(args.private_connectivity.read_text())
        for key in ("ssid","password"):
            value=private.get(key)
            if isinstance(value,str) and value:secrets.append(value.encode())
        del private
    if args.private_sdk_token:
        value=args.private_sdk_token.read_text().strip()
        if not value:raise RuntimeError("Empty private token exclusion input")
        secrets.append(value.encode())
    for name,data in entries.items():
        if any(value in data for value in secrets):
            raise RuntimeError("Local private value found in package entry: "+name)
    del secrets
    manifest={"base_commit":"ae7869d53db45a860c6761396badafea0423f388",
              "checkout_head":subprocess.check_output(["git","rev-parse","HEAD"],cwd=root,text=True).strip(),
              "files":{n:hashlib.sha256(b).hexdigest() for n,b in entries.items()},
              "private_assets_included":False,"credentials_included":False,"partition_backups_included":False,
              "application_flash_address":"0x08040000" if args.firmware else None}
    entries["manifest.json"]=json.dumps(manifest,indent=2,sort_keys=True).encode()+b"\n"
    args.out.parent.mkdir(parents=True,exist_ok=True)
    with zipfile.ZipFile(args.out,"w",compression=zipfile.ZIP_DEFLATED,compresslevel=9) as archive:
        for name,data in sorted(entries.items()):
            info=zipfile.ZipInfo(name,date_time=(2026,11,29,0,0,0))
            info.compress_type=zipfile.ZIP_DEFLATED
            info.external_attr=(0o100755 if Path(name).suffix in {".sh",".py"} else 0o100644)<<16
            archive.writestr(info,data)
    with zipfile.ZipFile(args.out) as archive:
        if archive.testzip() is not None:raise RuntimeError("ZIP readback failed")
        for name,data in entries.items():
            if archive.read(name)!=data:raise RuntimeError("Package readback mismatch")
    print(json.dumps({"files":len(entries),"bytes":args.out.stat().st_size,
                      "sha256":hashlib.sha256(args.out.read_bytes()).hexdigest(),
                      "private_assets_included":False,"credentials_included":False,"partition_backups_included":False}))


if __name__=="__main__":main()
