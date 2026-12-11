#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
"""Prepare a new isolated PDM library (Mbed GIGA core 4.6.0) with the secure lifecycle patch.

Copies the core's own libraries/PDM (read only, every file checksum-pinned)
into a NEW directory and applies patches/arduino-pdm-giga-4.6.0-secure.patch
(partial-init teardown, OOM checks, per-session diagnostics, buffer wipes).
The core install is never edited. Pass the result to build.sh as
GIGA_PDM_LIBRARY; its include path is verified there.
"""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess

PATCH = Path(__file__).resolve().parents[1] / "patches" / "arduino-pdm-giga-4.6.0-secure.patch"
PATCH_SHA256 = "80a240dcb641559fced3fee8814399f8438126458ad9f9bb55cb2db49f4130cd"
START_PATCH = PATCH.with_name("arduino-pdm-giga-start-trace.patch")
START_PATCH_SHA256 = "45db707d4b9ee185d416c757059a85ab8eefbc87482ccbec26894bdfaa3d2b1d"
# The official arduino:mbed_giga 4.6.0 libraries/PDM files the patch touches.
ORIGINAL = {
    "src/PDM.h": "71c4dd85e21c1a9c8806e3457bfd1f9f0113549da74a0a9b3b33aed6c5c55bf7",
    "src/STM32H747_dfsdm/PDM.cpp": "f021214c2780ba1804c772111149ea79f25b0a7ca29705f62897724ae0c414f6",
    "src/STM32H747_dfsdm/audio.c": "be799d70f1244e87866ec26cd49c11e58d88e0cc5e8ea3cc702226d231ceecb0",
    "src/STM32H747_dfsdm/audio.h": "a99ba603e6cf73186e952aa7c345ab5574d7c9bb478ca8e511179ef9836c6796",
    "src/utility/PDMDoubleBuffer.cpp": "8cf35d3d4f5136d2e4b8dc2ef3b587d5b277fe8f064490d7b19c37905318751e",
}
MARKERS = {"src/STM32H747_dfsdm/PDM.cpp": ("py_audio_wipe",), "src/STM32H747_dfsdm/audio.c": ("g_pdm_diag", "py_audio_wipe")}


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--core", type=Path, required=True,
                    help="the official core root, e.g. <data>/packages/arduino/hardware/mbed_giga/4.6.0 (read only)")
    ap.add_argument("--destination", type=Path, required=True, help="a NEW directory; the library lands in <destination>/PDM")
    args = ap.parse_args()
    if sha(PATCH) != PATCH_SHA256 or sha(START_PATCH) != START_PATCH_SHA256:
        raise RuntimeError("PDM patch checksum mismatch")
    src = (args.core / "libraries" / "PDM").resolve()
    for rel, want in ORIGINAL.items():
        if sha(src / rel) != want:
            raise RuntimeError("core PDM file is not the official 4.6.0 one: " + rel)
    if args.destination.exists() and any(args.destination.iterdir()):
        raise RuntimeError("Destination is not empty")
    lib = args.destination.resolve() / "PDM"
    for path in sorted(src.rglob("*")):
        rel = path.relative_to(src)
        if path.is_symlink():
            raise RuntimeError("unexpected symlink in core PDM: " + str(rel))
        if path.is_dir():
            (lib / rel).mkdir(parents=True, exist_ok=True)
        elif path.is_file():
            (lib / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(path, lib / rel)
    for patch in (PATCH, START_PATCH):
        subprocess.run(["patch", "-p1", "--batch", "--forward", "-i", str(patch)], cwd=lib, check=True,
                       stdout=subprocess.DEVNULL)
    for leftover in list(lib.rglob("*.orig")) + list(lib.rglob("*.rej")):
        leftover.unlink()
    for rel, markers in MARKERS.items():
        text = (lib / rel).read_text()
        for m in markers:
            if m not in text:
                raise RuntimeError("patch marker missing in %s: %s" % (rel, m))
    for rel, want in ORIGINAL.items():
        if sha(src / rel) != want:
            raise RuntimeError("core PDM file changed: " + rel)
    print(json.dumps({"library": str(lib), "patch": PATCH.name, "patch_sha256": PATCH_SHA256,
                      "start_patch": START_PATCH.name, "start_patch_sha256": START_PATCH_SHA256,
                      "patched": {rel: sha(lib / rel) for rel in ORIGINAL}, "core_unchanged": True}, indent=2))


if __name__ == "__main__":
    main()
