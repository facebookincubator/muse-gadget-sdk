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

"""tools/flash_backup.py, the device guides' flash backup, against a stand-in esptool: each unit keeps a backup of
its own, private, and the file is all it prints on stdout; a unit's backup is never replaced (and a chained erase
doesn't run); a failed read keeps nothing."""

import os
import stat
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TOOL = ROOT / "tools" / "flash_backup.py"

# esptool's own output for read-mac (cmds.py: label padded to 20) and read-flash's file. FAKE_MACS: the chip on the
# port at each read-mac in turn (the last stays).
FAKE_ESPTOOL = textwrap.dedent("""\
    import os, sys
    args = sys.argv[1:]
    with open(os.environ["FAKE_LOG"], "a") as log:
        log.write(" ".join(args) + "\\n")
    print("esptool v5.7.0")   # as esptool, on stdout
    macs = os.environ["FAKE_MACS"].split(",")
    n = sum(1 for line in open(os.environ["FAKE_LOG"]) if "read-mac" in line)
    mac = macs[min(max(n, 1), len(macs)) - 1]   # the chip as of the last read-mac
    if "read-mac" in args:
        print("Chip type:          ESP32-S3 (QFN56) (revision v0.2)")
        print("MAC:                " + mac)
    elif "read-flash" in args:
        with open(args[-1], "wb") as f:
            f.write((b"flash of " + mac.encode()).ljust(int(args[-2], 0), b"\\xff"))   # SIZE bytes, as read
        print("Read 16777216 bytes from 0x00000000 in 270.1 seconds (497.0 kbit/s) to '%s'." % args[-1])
        sys.exit(int(os.environ.get("FAKE_READ_RC", "0")))
""")


@unittest.skipIf(os.name == "nt", "the POSIX backups folder")
class FlashBackupTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="flash-backup-"))
        self.addCleanup(subprocess.run, ["rm", "-rf", str(self.tmp)])
        (self.tmp / "fake" / "esptool").mkdir(parents=True)
        (self.tmp / "fake" / "esptool" / "__init__.py").write_text("")
        (self.tmp / "fake" / "esptool" / "__main__.py").write_text(FAKE_ESPTOOL)
        self.backups = self.tmp / "home" / ".local" / "share" / "muse-gadgets" / "backups"
        self.log = self.tmp / "esptool.log"

    def backup(self, macs: str, read_rc: int = 0, size: str = "0x1000",
               after: str = "") -> subprocess.CompletedProcess:
        if self.log.exists():
            self.log.unlink()   # each run's own calls
        env = {**os.environ, "HOME": str(self.tmp / "home"), "PYTHONPATH": str(self.tmp / "fake"),
               "FAKE_MACS": macs, "FAKE_LOG": str(self.log), "FAKE_READ_RC": str(read_rc)}
        return subprocess.run([sys.executable, str(TOOL), "rorolee", "--chip", "esp32s3", "-p", "PORT",
                               *(["--after", after] if after else []), "0", size],
                              env=env, capture_output=True, text=True, timeout=60, preexec_fn=lambda: os.umask(0o022))

    def calls(self) -> list[str]:
        return self.log.read_text().splitlines() if self.log.exists() else []

    def reads(self) -> int:
        return sum("read-flash" in c for c in self.calls())

    def left_as(self) -> str:
        """How the board was left: the last connection's --after."""
        last = self.calls()[-1].split()
        return last[last.index("--after") + 1]

    def test_each_unit_keeps_its_own_private_backup(self) -> None:
        first = self.backup("24:58:7c:aa:bb:01")
        second = self.backup("24:58:7c:aa:bb:02")
        self.assertEqual((first.returncode, second.returncode), (0, 0), first.stderr + second.stderr)
        one, two = Path(first.stdout.strip()), Path(second.stdout.strip())
        self.assertEqual(first.stdout, f"{one}\n")   # the file alone, for F=$(...): esptool's lines go to stderr
        self.assertEqual((one, two), (self.backups / "rorolee-24587caabb01.bin",
                                      self.backups / "rorolee-24587caabb02.bin"))
        self.assertEqual(one.read_bytes()[:26], b"flash of 24:58:7c:aa:bb:01")
        self.assertEqual(two.read_bytes()[:26], b"flash of 24:58:7c:aa:bb:02")
        self.assertEqual(stat.S_IMODE(one.stat().st_mode), 0o600)
        self.assertEqual(stat.S_IMODE(self.backups.stat().st_mode), 0o700)

    def test_a_units_backup_is_never_replaced(self) -> None:
        self.assertEqual(self.backup("24:58:7c:aa:bb:01", after="no-reset").returncode, 0)
        self.assertEqual(self.left_as(), "no-reset")   # kept in its loader, as asked
        again = self.backup("24:58:7c:aa:bb:01")
        self.assertEqual(again.returncode, 3, again.stderr)   # nonzero: `flash_backup.py ... && erase` stops
        self.assertEqual(self.reads(), 0)
        self.assertEqual(self.left_as(), "hard-reset")   # restarted as by default, though nothing was read
        self.assertEqual((self.backups / "rorolee-24587caabb01.bin").read_bytes()[:26], b"flash of 24:58:7c:aa:bb:01")

    def test_another_size_under_the_name_is_kept_and_nothing_read(self) -> None:
        self.assertEqual(self.backup("24:58:7c:aa:bb:01", size="0x1000").returncode, 0)
        other = self.backup("24:58:7c:aa:bb:01", size="0x2000")
        self.assertEqual(other.returncode, 4, other.stderr)   # not "run the erase on its own": it isn't a full image
        self.assertEqual(self.reads(), 0)
        self.assertNotIn("on its own", other.stderr)

    def test_a_port_that_answers_as_another_chip_keeps_nothing(self) -> None:
        moved = self.backup("24:58:7c:aa:bb:01,24:58:7c:aa:bb:02")   # another unit on the port by the end
        self.assertNotEqual(moved.returncode, 0)
        self.assertEqual(moved.stdout, "")
        self.assertEqual(sorted(p.name for p in self.backups.iterdir()), [])

    def test_a_failed_read_keeps_nothing(self) -> None:
        failed = self.backup("24:58:7c:aa:bb:01", read_rc=2)
        self.assertNotEqual(failed.returncode, 0)
        self.assertEqual(sorted(p.name for p in self.backups.iterdir()), [])   # no .part left either
        self.assertEqual(self.backup("24:58:7c:aa:bb:01").returncode, 0)   # so the next try backs it up


if __name__ == "__main__":
    unittest.main()
