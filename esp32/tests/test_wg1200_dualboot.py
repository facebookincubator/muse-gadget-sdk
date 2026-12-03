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

"""Host test for tools/wg1200_dualboot.sh (backup, signed install, the unit
check before any write) and board.sh's hand-off to it.

Runs the script against fake `python3 -m esptool`, `espsecure.py` and `idf.py`
on PATH. The fake esptool reads one region per read_flash call, as esptool v5
does; at 0xC000 it returns the partition table in STUB_TABLE. The fake
espsecure.py prints to stdout, as the real one does.
"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "tools/wg1200_dualboot.sh"
PORT = "/dev/fake-wg1200"

# A retail WG1200's own partition table (WeatherXM's wg1200-firmware
# partitions_16MB_wxm.csv): (label, type, subtype, offset, size).
STOCK = [
    ("esp_secure_cert", 0x3F, 0x06, 0x00D000, 0x2000),
    ("nvs", 0x01, 0x02, 0x00F000, 0x4000),
    ("otadata", 0x01, 0x00, 0x013000, 0x2000),
    ("phy_init", 0x01, 0x01, 0x015000, 0x1000),
    ("factory", 0x00, 0x00, 0x020000, 0x400000),
    ("ota_0", 0x00, 0x10, 0x420000, 0x400000),
    ("ota_1", 0x00, 0x11, 0x820000, 0x400000),
    ("nvs_key", 0x01, 0x04, 0xC20000, 0x1000),
    ("spiffs", 0x01, 0x82, 0xC21000, 0x300000),
]
DUAL_BOOT = STOCK + [("muse_nvs", 0x01, 0x02, 0xF21000, 0x10000)]
# Another S3 board running Muse (partitions_muse.csv's layout).
OTHER_S3 = [
    ("nvs", 0x01, 0x02, 0x011000, 0x6000),
    ("otadata", 0x01, 0x00, 0x017000, 0x2000),
    ("phy_init", 0x01, 0x01, 0x019000, 0x1000),
    ("ota_0", 0x00, 0x10, 0x020000, 0x600000),
    ("ota_1", 0x00, 0x11, 0x620000, 0x600000),
]


def partition_table(rows, md5=True) -> bytes:
    """The table as ESP-IDF's gen_esp32part.py writes it: 32-byte entries,
    then the MD5 entry, padded with 0xFF."""
    out = b"".join(struct.pack("<2sBBII16sI", b"\xaa\x50", t, st, off, size, label.encode(), 0)
                   for label, t, st, off, size in rows)
    if md5:
        out += b"\xeb\xeb" + b"\xff" * 14 + hashlib.md5(out).digest()
    return out + b"\xff" * (0x1000 - len(out))

BACKUP_REGIONS = [
    ("0x000000", 0x16000, "low_flash_0x0_to_0x16000.bin"),
    ("0x00C000", 0x01000, "partition-table.bin"),
    ("0x00D000", 0x02000, "esp_secure_cert.bin"),
    ("0x00F000", 0x04000, "nvs.bin"),
    ("0x013000", 0x02000, "otadata.bin"),
    ("0x015000", 0x01000, "phy_init.bin"),
    ("0xC20000", 0x01000, "nvs_key.bin"),
]

FAKE_ESPTOOL = r"""
import json, os, sys

args = sys.argv[1:]
with open(os.environ["STUB_LOG"], "a") as log:
    log.write(json.dumps(["esptool", *args]) + "\n")
print("esptool v5 fake")
if "read_flash" in args:
    region = args[args.index("read_flash") + 1:]
    if len(region) != 3:
        sys.exit("read_flash takes one address, size and output file")
    offset, size, out = region
    if offset == os.environ.get("STUB_FAIL_READ_AT"):
        sys.exit("read failed")
    data = b"\xa5" * int(size, 0)
    if int(offset, 0) == 0xC000 and os.environ.get("STUB_TABLE"):
        data = open(os.environ["STUB_TABLE"], "rb").read()[:int(size, 0)]
    with open(out, "wb") as f:
        f.write(data)
"""

FAKE_ESPSECURE = r"""
import json, os, sys

args = sys.argv[1:]
with open(os.environ["STUB_LOG"], "a") as log:
    log.write(json.dumps(["espsecure", *args]) + "\n")
print("espsecure.py v5 fake")
print("STUB-ESPSECURE-STDOUT " + args[0])
if args[0] == os.environ.get("STUB_FAIL_ESPSECURE"):
    sys.exit("espsecure failed")
if args[0] == "sign_data":
    with open(args[args.index("--output") + 1], "wb") as f:
        f.write(b"signed")
"""


class Wg1200DualbootTest(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)
        self.stubs = self.tmp / "stubs"
        self.stubs.mkdir()
        self.log = self.tmp / "calls.jsonl"
        self.log.write_text("")
        self.backup_dir = self.tmp / "backup"
        self.build_dir = self.tmp / "build"
        (self.build_dir / "partition_table").mkdir(parents=True)
        (self.build_dir / "partition_table/partition-table.bin").write_bytes(b"pt")
        (self.build_dir / "muse-gadget.bin").write_bytes(b"unsigned")
        self.key = self.tmp / "key.pem"
        self.key.write_text("fake key\n")
        self.table = self.tmp / "table.bin"
        self.table.write_bytes(partition_table(STOCK))

        (self.stubs / "fake_esptool.py").write_text(FAKE_ESPTOOL)
        (self.stubs / "fake_espsecure.py").write_text(FAKE_ESPSECURE)
        real = sys.executable
        # `python3 -m esptool` goes to the fake; every other python3 call in
        # the script (the otadata generator) runs the real interpreter.
        self.stub("python3", f"""#!/bin/sh
if [ "$1" = "-m" ] && [ "$2" = "esptool" ]; then
    shift 2
    exec "{real}" "{self.stubs}/fake_esptool.py" "$@"
fi
exec "{real}" "$@"
""")
        self.stub("espsecure.py", f'#!/bin/sh\nexec "{real}" "{self.stubs}/fake_espsecure.py" "$@"\n')
        self.stub("idf.py", "#!/bin/sh\nexit 0\n")

    def stub(self, name: str, body: str) -> None:
        path = self.stubs / name
        path.write_text(body)
        path.chmod(path.stat().st_mode | stat.S_IXUSR)

    def run_script(self, *args: str, **env: str) -> subprocess.CompletedProcess[str]:
        full_env = {
            **os.environ,
            "PATH": f"{self.stubs}{os.pathsep}{os.environ['PATH']}",
            "STUB_LOG": str(self.log),
            "BUILD_DIR": str(self.build_dir),
            "BACKUP_DIR": str(self.backup_dir),
            "STUB_TABLE": str(self.table),
            **env,
        }
        full_env.pop("PORT", None)
        if "BAUD" not in env:
            full_env.pop("BAUD", None)
        if "WXM_SIGNING_KEY" not in env:
            full_env.pop("WXM_SIGNING_KEY", None)
        return subprocess.run(
            ["/bin/bash", str(SCRIPT), *args], env=full_env, capture_output=True, text=True,
        )

    def calls(self, tool: str) -> list[list[str]]:
        lines = [json.loads(line) for line in self.log.read_text().splitlines()]
        return [line[1:] for line in lines if line[0] == tool]

    def read_regions(self) -> list[list[str]]:
        return [c[c.index("read_flash") + 1:] for c in self.calls("esptool") if "read_flash" in c]

    def writes(self) -> list[list[str]]:
        return [c[c.index("write_flash") + 1:] for c in self.calls("esptool") if "write_flash" in c]

    def test_backup_reads_each_region_in_its_own_call(self) -> None:
        result = self.run_script("backup", PORT)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(
            self.read_regions(),
            [[offset, f"0x{size:05x}", str(self.backup_dir / name)] for offset, size, name in BACKUP_REGIONS],
        )
        for call in self.calls("esptool"):
            self.assertEqual(call[:call.index("read_flash")],
                             ["--chip", "esp32s3", "-p", PORT, "-b", "460800", "--no-stub"])
        self.assertEqual(
            {p.name: p.stat().st_size for p in self.backup_dir.iterdir()},
            {name: size for _, size, name in BACKUP_REGIONS},
        )

    def test_backup_stops_at_the_first_failed_read(self) -> None:
        result = self.run_script("backup", PORT, STUB_FAIL_READ_AT="0x00F000")
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual([r[0] for r in self.read_regions()], ["0x000000", "0x00C000", "0x00D000", "0x00F000"])
        self.assertNotIn("Backup saved", result.stdout)

    def test_signed_install_writes_only_the_signed_image_path(self) -> None:
        result = self.run_script("install", PORT, WXM_SIGNING_KEY=str(self.key))
        self.assertEqual(result.returncode, 0, result.stderr)
        signed = str(self.build_dir / "muse-gadget-signed.bin")
        self.assertEqual([c[0] for c in self.calls("espsecure")], ["sign_data", "verify_signature"])
        [write] = self.writes()
        self.assertEqual(write, [
            "0x00C000", str(self.build_dir / "partition_table/partition-table.bin"),
            "0x013000", str(self.build_dir / "otadata_ota1.bin"),
            "0x820000", signed,
        ])
        self.assertNotIn("STUB-ESPSECURE-STDOUT", result.stdout)
        self.assertIn("STUB-ESPSECURE-STDOUT sign_data", result.stderr)
        self.assertIn("STUB-ESPSECURE-STDOUT verify_signature", result.stderr)

    def test_unsigned_install_writes_the_build_image(self) -> None:
        result = self.run_script("install", PORT)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.calls("espsecure"), [])
        [write] = self.writes()
        self.assertEqual(write[-2:], ["0x820000", str(self.build_dir / "muse-gadget.bin")])

    def test_install_writes_nothing_when_signing_or_verification_fails(self) -> None:
        for step in ("sign_data", "verify_signature"):
            with self.subTest(step=step):
                self.log.write_text("")
                result = self.run_script("install", PORT, WXM_SIGNING_KEY=str(self.key), STUB_FAIL_ESPSECURE=step)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(self.calls("esptool"), [])


    def test_nothing_is_written_to_a_board_without_a_wg1200_table(self) -> None:
        tables = {
            "another S3": partition_table(OTHER_S3),
            "blank flash": b"\xff" * 0x1000,
            "not a table": b"\xa5" * 0x1000,
            "bad checksum": partition_table(STOCK)[:0x135] + b"\x00" + partition_table(STOCK)[0x136:],
        }
        for name, table in tables.items():
            for command in ("install", "boot-muse", "boot-weatherxm"):
                with self.subTest(board=name, command=command):
                    self.log.write_text("")
                    self.table.write_bytes(table)
                    result = self.run_script(command, PORT)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertEqual(self.writes(), [])
                    self.assertIn("nothing written", result.stderr)

    def test_a_stock_or_dual_boot_wg1200_is_written(self) -> None:
        for name, table in (("stock", partition_table(STOCK)), ("dual-boot", partition_table(DUAL_BOOT)),
                            ("no checksum", partition_table(STOCK, md5=False))):
            for command in ("install", "boot-muse"):
                with self.subTest(table=name, command=command):
                    self.log.write_text("")
                    self.table.write_bytes(table)
                    result = self.run_script(command, PORT)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(len(self.writes()), 1)
                    self.assertEqual(self.read_regions()[0][:2], ["0x00C000", "0x1000"])

    def test_backups_default_to_a_private_directory_outside_the_checkout(self) -> None:
        home = self.tmp / "home"
        home.mkdir()
        env = {k: v for k, v in os.environ.items() if k != "XDG_DATA_HOME"}
        env.update(PATH=f"{self.stubs}{os.pathsep}{os.environ['PATH']}", STUB_LOG=str(self.log),
                   HOME=str(home), BUILD_DIR=str(self.build_dir))
        result = subprocess.run(["/bin/bash", str(SCRIPT), "backup", PORT], env=env, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        backups = home / ".local/share/muse-gadgets/wg1200-backups"
        self.assertEqual({p.name for p in backups.iterdir()}, {name for _, _, name in BACKUP_REGIONS})
        self.assertEqual(stat.S_IMODE(backups.stat().st_mode), 0o700)
        for p in backups.iterdir():
            self.assertEqual(stat.S_IMODE(p.stat().st_mode), 0o600, p.name)
        self.assertFalse((ROOT.parent / "backups/wg1200_stock_backup").exists())

    def test_an_earlier_backups_files_become_private(self) -> None:
        self.backup_dir.mkdir()
        old = self.backup_dir / "esp_secure_cert.bin"
        old.write_bytes(b"old")
        old.chmod(0o644)
        result = self.run_script("backup", PORT)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(stat.S_IMODE(old.stat().st_mode), 0o600)

    def test_a_backup_directory_in_the_checkout_is_refused(self) -> None:
        link = self.tmp / "link-into-checkout"
        link.symlink_to(ROOT.parent)
        for where in (ROOT.parent / "backups/wg1200_stock_backup", ROOT / "backups", link / "backups"):
            with self.subTest(where=str(where)):
                self.log.write_text("")
                result = self.run_script("backup", PORT, BACKUP_DIR=str(where))
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("inside the checkout", result.stderr)
                self.assertEqual(self.calls("esptool"), [])
                self.assertFalse(where.exists())

    def test_a_build_directory_git_tracks_is_refused(self) -> None:
        inside = subprocess.run(["git", "-C", str(ROOT), "rev-parse", "--is-inside-work-tree"],
                                capture_output=True, text=True)
        if inside.stdout.strip() != "true":
            self.skipTest("not a git checkout")
        for command in ("install", "boot-muse", "boot-weatherxm", "build"):
            with self.subTest(command=command):
                self.log.write_text("")
                result = self.run_script(command, PORT, BUILD_DIR=str(ROOT / "tools"))
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("git tracks", result.stderr)
                self.assertEqual(self.calls("esptool"), [])


class BoardShHandoffTest(unittest.TestCase):
    """board.sh flash wg1200 writes the image of the options it was given."""

    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)
        self.root = self.tmp / "esp32"
        for rel in ("tools/muse/board.sh", "tools/muse/ports.py", "tools/wg1200_dualboot.sh",
                    "partitions_wg1200_dualboot.csv"):
            (self.root / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(ROOT / rel, self.root / rel)
        for build in ("build-muse-wxm-wg1200", "build-muse-wxm-wg1200-bench"):
            (self.root / build / "partition_table").mkdir(parents=True)
            (self.root / build / "partition_table/partition-table.bin").write_bytes(b"pt")
            (self.root / build / "muse-gadget.bin").write_bytes(build.encode())
        stubs = self.tmp / "stubs"
        stubs.mkdir()
        (stubs / "fake_esptool.py").write_text(FAKE_ESPTOOL)
        (stubs / "python3").write_text(f"""#!/bin/sh
if [ "$1" = "-m" ] && [ "$2" = "esptool" ]; then
    shift 2
    exec "{sys.executable}" "{stubs}/fake_esptool.py" "$@"
fi
exec "{sys.executable}" "$@"
""")
        (stubs / "idf.py").write_text("#!/bin/sh\nexit 0\n")
        for name in ("python3", "idf.py"):
            (stubs / name).chmod(0o755)
        self.table = self.tmp / "table.bin"
        self.table.write_bytes(partition_table(STOCK))
        self.log = self.tmp / "calls.jsonl"
        self.log.write_text("")
        self.env = {k: v for k, v in os.environ.items() if k not in ("BUILD_DIR", "PORT", "WXM_SIGNING_KEY")}
        self.env.update(PATH=f"{stubs}{os.pathsep}{os.environ['PATH']}", HOME=str(self.tmp),
                        STUB_LOG=str(self.log), STUB_TABLE=str(self.table), MUSE_BENCH="1")

    def flashed_image(self, *command: str) -> str:
        result = subprocess.run(["/bin/bash", *command], env=self.env, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        lines = [json.loads(line) for line in self.log.read_text().splitlines()]
        [write] = [line for line in lines if "write_flash" in line]
        return write[write.index("0x820000") + 1]

    def test_a_bench_flash_writes_the_bench_build(self) -> None:
        image = self.flashed_image(str(self.root / "tools/muse/board.sh"), "flash", "wg1200", PORT)
        self.assertEqual(image, str(self.root / "build-muse-wxm-wg1200-bench/muse-gadget.bin"))

    def test_the_helper_on_its_own_installs_the_bench_build(self) -> None:
        image = self.flashed_image(str(self.root / "tools/wg1200_dualboot.sh"), "install", PORT)
        self.assertEqual(image, str(self.root / "build-muse-wxm-wg1200-bench/muse-gadget.bin"))


if __name__ == "__main__":
    unittest.main()
