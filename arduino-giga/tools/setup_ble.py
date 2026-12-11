#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
"""Prepare an isolated, patched copy of ArduinoBLE 2.1.1 for the GIGA target.

Never edits an existing install. The official library archive is checked
against its pinned SHA-256 (the Arduino library index's value), extracted
with a strict zip extractor into a NEW directory, and patched with, in order:

- patches/arduinoble-2.1.1-rx-ring.patch: only makes the HCI receive ring's
  size a build setting (MG_GIGA_BLE_RX_RING, default 256 as upstream;
  tools/build.sh passes 8192);
- patches/arduinoble-2.1.1-disconnect-diagnostics.patch: records the last HCI
  Disconnection Complete event (status, reason, handle; numbers only) before
  the library's handlers and the sketch's BLEDisconnected handler run, behind
  HCIClass getters (HCI.disconnectCount(), lastDisconnectReason(), ...).

Every patched file is checked against its pinned SHA-256, so a run reproduces
the library byte for byte. Pass the printed library path to build.sh as
GIGA_BLE_LIBRARY.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import stat
import subprocess
import zipfile

PINNED_SHA256 = "069e2d42f2c15ebf24462efe72633d66210a753e65efa5f808d7e1c19f026f23"
TOP = "ArduinoBLE-2.1.1"
PATCHES = [Path(__file__).resolve().parents[1] / "patches" / name for name in
           ("arduinoble-2.1.1-rx-ring.patch", "arduinoble-2.1.1-disconnect-diagnostics.patch")]
PATCH = PATCHES[0]  # kept for callers of the first version
# The files the patches change or add, as they must come out (sha256).
PATCHED_SHA256 = {
    "src/utility/HCICordioTransport.h": "5d3f69f1a57072fd27c727f650fb099a422803582cbc0f6864b1635521c08962",
    "src/utility/HCI.cpp": "0a39ce99b0f35c4eea6f7ef2aab233cdebcefa4d4754e72880e640c93e2df7a1",
    "src/utility/HCI.h": "7309f0426718cb8384d78412796323da8557d9a6f0244987313788ff44cf1112",
    "src/utility/HCIDisconnectDiag.h": "9eadb632664c42177d522cac36e685f25ca874317f0788e1c9b9c9fa5959a78d",
}
MAX_ENTRIES = 2000
MAX_BYTES = 64 * 1024 * 1024


class UnsafeArchive(RuntimeError):
    pass


def safe_extract_zip(archive, dest, top=TOP):
    """Extracts `archive` (one top-level directory, stripped) into the new or
    empty directory `dest`: regular files and directories only (zip symlinks
    and other types refused), no absolute or '..' paths, bounded size."""
    dest = Path(dest)
    dest.mkdir(parents=True, exist_ok=True)
    if any(dest.iterdir()):
        raise RuntimeError(f"Destination is not empty: {dest}")
    with zipfile.ZipFile(archive) as z:
        infos = z.infolist()
        if len(infos) > MAX_ENTRIES:
            raise UnsafeArchive("Too many entries")
        total, plan, seen = 0, [], set()
        for info in infos:
            name = info.filename
            if not name or "\\" in name or "\0" in name or name.startswith("/"):
                raise UnsafeArchive(f"Unsafe entry: {name!r}")
            parts = [p for p in PurePosixPath(name).parts if p not in ("", ".")]
            if not parts or ".." in parts or parts[0] != top:
                raise UnsafeArchive(f"Unsafe entry: {name!r}")
            mode = (info.external_attr >> 16) & 0xFFFF
            is_dir = name.endswith("/")
            # Some zip writers (Python 3.12's writestr) store permission bits
            # without a file type: those are plain files/directories by name.
            if stat.S_IFMT(mode) and not (stat.S_ISREG(mode) or stat.S_ISDIR(mode)):
                raise UnsafeArchive(f"Unsupported entry type: {name!r}")
            rel = tuple(parts[1:])
            if rel in seen:
                raise UnsafeArchive(f"Duplicate entry: {name!r}")
            seen.add(rel)
            total += info.file_size
            if total > MAX_BYTES:
                raise UnsafeArchive("Archive too large")
            plan.append((info, rel, is_dir))
        for info, rel, is_dir in plan:
            if not rel:
                continue
            target = dest.joinpath(*rel)
            if is_dir:
                target.mkdir(parents=True, exist_ok=True)
                continue
            target.parent.mkdir(parents=True, exist_ok=True)
            fd = os.open(target, os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_NOFOLLOW", 0), 0o644)
            with os.fdopen(fd, "wb") as out, z.open(info) as src:
                for chunk in iter(lambda: src.read(1 << 20), b""):
                    out.write(chunk)


def tree_sha256(root):
    """One digest over every regular file under `root` (relative path and bytes), read only."""
    h = hashlib.sha256()
    root = Path(root)
    for path in sorted(p for p in root.rglob("*") if p.is_file() and not p.is_symlink()):
        rel = path.relative_to(root).as_posix().encode()
        h.update(len(rel).to_bytes(4, "big") + rel)
        data = path.read_bytes()
        h.update(len(data).to_bytes(8, "big") + data)
    return h.hexdigest()


def check_patched(lib, expected=None):
    """The markers each patch leaves, then every patched file's pinned hash."""
    lib = Path(lib)
    transport = (lib / "src/utility/HCICordioTransport.h").read_text()
    if "RingBufferN<MG_GIGA_BLE_RX_RING> _rxBuf;" not in transport or "RingBufferN<256>" in transport:
        raise RuntimeError("Receive ring patch did not apply")
    hci_h = (lib / "src/utility/HCI.h").read_text()
    hci_cpp = (lib / "src/utility/HCI.cpp").read_text()
    if "uint8_t lastDisconnectReason() const" not in hci_h or '#include "HCIDisconnectDiag.h"' not in hci_h:
        raise RuntimeError("Disconnect diagnostics patch did not apply (HCI.h)")
    record = hci_cpp.find("hciParseDisconnComplete(pdata, _lastDisconnect)")
    handlers = hci_cpp.find("ATT.removeConnection(disconnComplete->handle, disconnComplete->reason);")
    if record < 0 or handlers < 0 or record > handlers:
        raise RuntimeError("Disconnect diagnostics patch did not apply (HCI.cpp: recorded before the handlers)")
    hashes = {rel: hashlib.sha256((lib / rel).read_bytes()).hexdigest() for rel in PATCHED_SHA256}
    expected = PATCHED_SHA256 if expected is None else expected
    bad = sorted(rel for rel, digest in expected.items() if hashes.get(rel) != digest)
    if bad:
        raise RuntimeError("Patched files differ from the pinned result: " + ", ".join(bad))
    return hashes


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--archive", type=Path, required=True, help="ArduinoBLE-2.1.1.zip (official, from the Arduino library index)")
    ap.add_argument("--destination", type=Path, required=True, help="a NEW directory; the library lands in <destination>/ArduinoBLE")
    ap.add_argument("--original", type=Path, help="an existing ArduinoBLE install to prove unchanged (read only)")
    args = ap.parse_args()
    digest = hashlib.sha256(args.archive.read_bytes()).hexdigest()
    if digest != PINNED_SHA256:
        raise RuntimeError("ArduinoBLE archive checksum mismatch")
    before = None
    if args.original:
        before = tree_sha256(args.original)
    lib = args.destination.resolve() / "ArduinoBLE"
    if args.destination.exists() and any(args.destination.iterdir()):
        raise RuntimeError(f"Destination exists and is not empty: {args.destination}")
    safe_extract_zip(args.archive, lib)
    for patch in PATCHES:
        subprocess.run(["patch", "-p1", "--batch", "--forward", "--no-backup-if-mismatch", "-i", str(patch)],
                       cwd=lib, check=True, stdout=subprocess.DEVNULL)
    hashes = check_patched(lib)
    result = {"library": str(lib), "archive_sha256": digest,
              "patches": {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in PATCHES},
              "patched_files_sha256": hashes,
              "patched_header_sha256": hashes["src/utility/HCICordioTransport.h"]}
    if args.original:
        after = tree_sha256(args.original)
        result["original_unchanged"] = before == after
        result["original_tree_sha256"] = after
        result["original_header_still_256"] = "RingBufferN<256> _rxBuf;" in (args.original / "src/utility/HCICordioTransport.h").read_text()
        result["original_without_disconnect_diagnostics"] = "lastDisconnectReason" not in (args.original / "src/utility/HCI.h").read_text()
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
