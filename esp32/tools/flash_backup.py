#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""A board's flash backup, one per unit:

    tools/flash_backup.py NAME --chip CHIP -p PORT [-b BAUD] [--after no-reset] [--paced] [OFFSET SIZE]

Reads SIZE bytes of flash at OFFSET (all of it by default) into NAME-MAC.bin (the chip's MAC, hex) in the backups
folder, ~/.local/share/muse-gadgets/backups (0700; on Windows %LOCALAPPDATA%\\muse-gadgets\\backups, which only
you can read), and prints the file: on stdout, alone (esptool's output goes to stderr), so F=$(...) takes it. The
file is 0600, and a second unit of the same board never replaces the first's. It holds the unit's identity (its
NVS, any factory data). A backup of that size already there for that unit is kept: this stops, exit 3, before
reading anything, so a command chained after it with && (an erase) doesn't run either; one of another size, exit
4. A read that fails, or a port that answers with another chip's MAC after the read, leaves no file. The board stays
in its loader from the first connection to the last (one put there by hand isn't restarted in between), and then
--after applies (default hard-reset). --paced reads through tools/muse/paced_esptool.py (the SenseCAP Watcher's
CH342 bridge).
"""
from __future__ import annotations

import argparse
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

PACED = Path(__file__).resolve().parent / "muse" / "paced_esptool.py"


def folder() -> Path:
    if os.name == "nt":
        d = Path(os.environ["LOCALAPPDATA"]) / "muse-gadgets" / "backups"
        d.mkdir(parents=True, exist_ok=True)
        subprocess.run(["icacls", str(d), "/inheritance:r", "/grant:r", f"{os.environ['USERNAME']}:(OI)(CI)F"],
                       check=True, stdout=subprocess.DEVNULL)
        return d
    d = Path.home() / ".local" / "share" / "muse-gadgets" / "backups"
    d.mkdir(mode=0o700, parents=True, exist_ok=True)
    d.chmod(0o700)
    return d


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    p.add_argument("name", help="the board, as the backup's name starts (rorolee, sticks3)")
    p.add_argument("--chip", required=True)
    p.add_argument("-p", "--port", required=True)
    p.add_argument("-b", "--baud")
    p.add_argument("--after", help="as esptool's --after, once done (no-reset: the board stays in its loader)")
    p.add_argument("--paced", action="store_true", help="through tools/muse/paced_esptool.py")
    p.add_argument("offset", nargs="?", default="0")
    p.add_argument("size", nargs="?", default="ALL")
    a = p.parse_intermixed_args()   # NAME, options, then OFFSET SIZE: plain parse_args drops those before 3.13
    if not re.fullmatch(r"[a-z0-9][a-z0-9.-]*", a.name):
        p.error("NAME: lowercase letters, digits, dots and hyphens")
    esptool = [sys.executable, str(PACED)] if a.paced else [sys.executable, "-m", "esptool"]
    esptool += ["--chip", a.chip, "-p", a.port, *(["-b", a.baud] if a.baud else [])]
    after = a.after or "hard-reset"

    def chip_mac(reset: str) -> str | None:
        r = subprocess.run([*esptool, "--after", reset, "read-mac"], capture_output=True, text=True)
        m = re.search(r"^MAC:\s*((?:[0-9a-f]{2}:){5,7}[0-9a-f]{2})\s*$", r.stdout, re.M | re.I)
        if r.returncode or not m:
            sys.stderr.write(r.stdout[-2000:] + r.stderr[-2000:] + "\nflash_backup: couldn't read the chip's MAC\n")
            return None
        return m.group(1).replace(":", "").lower()

    mac = chip_mac("no-reset")
    if mac is None:
        return 2
    d = folder()
    dest = d / f"{a.name}-{mac}.bin"
    if dest.exists():
        have = dest.stat().st_size
        try:
            want = None if a.size.upper() == "ALL" else int(a.size, 0)
        except ValueError:
            want = None
        chip_mac(after)   # leave the board as --after says
        if want is not None and have != want:
            sys.stderr.write(f"flash_backup: {dest} holds {have} bytes, not {want}: another backup has that name; "
                             "it is kept, and nothing was read: pick another NAME\n")
            return 4
        sys.stderr.write(f"flash_backup: {dest} ({have} bytes) is already this unit's backup, and it is kept: "
                         "run the next step (flash or erase) on its own\n")
        return 3
    os.umask(0o077)
    fd, part = tempfile.mkstemp(dir=d, prefix=f".{dest.name}.", suffix=".part")   # this run's own, 0600
    os.close(fd)
    try:
        read = subprocess.run([*esptool, "--after", "no-reset", "read-flash", a.offset, a.size, part],
                              stdout=sys.stderr)
        if read.returncode:
            sys.stderr.write("flash_backup: the read failed; nothing was kept\n")
            return read.returncode
        again = chip_mac(after)
        if again != mac:
            sys.stderr.write(f"flash_backup: the port answered as {again or 'nothing'} after reading {mac}; "
                             "nothing was kept\n")
            return 2
        try:
            os.link(part, dest)   # never over a backup that appeared meanwhile
        except FileExistsError:
            sys.stderr.write(f"flash_backup: {dest} appeared meanwhile, and it is kept\n")
            return 3
    finally:
        os.unlink(part)
    print(dest)
    return 0


if __name__ == "__main__":
    sys.exit(main())
