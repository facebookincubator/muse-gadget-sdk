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

"""Host test for tools/wg1200_dualboot.sh (backup and signed install).

Runs the script against fake `python3 -m esptool`, `espsecure.py` and `idf.py`
on PATH. The fake esptool reads one region per read_flash call, as esptool v5
does, and the fake espsecure.py prints to stdout, as the real one does.
"""

from __future__ import annotations

import json
import os
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "tools/wg1200_dualboot.sh"
PORT = "/dev/fake-wg1200"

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
    with open(out, "wb") as f:
        f.write(b"\xa5" * int(size, 0))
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
        [write] = self.calls("esptool")
        self.assertEqual(write[write.index("write_flash") + 1:], [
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
        [write] = self.calls("esptool")
        self.assertEqual(write[-2:], ["0x820000", str(self.build_dir / "muse-gadget.bin")])

    def test_install_writes_nothing_when_signing_or_verification_fails(self) -> None:
        for step in ("sign_data", "verify_signature"):
            with self.subTest(step=step):
                self.log.write_text("")
                result = self.run_script("install", PORT, WXM_SIGNING_KEY=str(self.key), STUB_FAIL_ESPSECURE=step)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(self.calls("esptool"), [])


if __name__ == "__main__":
    unittest.main()
