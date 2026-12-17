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

"""tools/muse/board.sh writes its build and flash logs in the board's build directory, readable by you
alone, never under a fixed name in a shared directory (where a link someone planted would redirect the
write). Runs board.sh in a scratch tree with fake idf.py, python and python3 on PATH."""

import os
import shutil
import stat
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

FAKE_IDF = """#!/bin/sh
echo "fake idf.py $*"
echo "main/app.c:1:1: error: fake failure"
exit 1
"""

# esptool (python -m esptool ...) and the port finder (python .../ports.py BOARD).
FAKE_PYTHON = """#!/bin/sh
case "$*" in
  *ports.py*) echo /dev/null ;;
  *write-flash*) i=0; while [ $i -lt 4 ]; do echo "Hash of data verified."; i=$((i + 1)); done ;;
esac
exit 0
"""

# The boot check reads the port: it succeeds at once.
FAKE_PYTHON3 = '#!/bin/sh\ncat > /dev/null; echo "booted: fake"; exit 0\n'


class BoardShLogs(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.tmp)
        self.root = Path(self.tmp, "checkout", "esp32")
        (self.root / "tools" / "muse").mkdir(parents=True)
        for name in ("tools/muse/board.sh", "tools/idf_env.sh", "tools/sdk_token.sh", "tools/sdkconfig.no_sdk_token"):
            shutil.copyfile(ROOT / name, self.root / name)
        bin_dir = Path(self.tmp, "bin")
        bin_dir.mkdir()
        for name, text in (("idf.py", FAKE_IDF), ("python", FAKE_PYTHON), ("python3", FAKE_PYTHON3)):
            (bin_dir / name).write_text(text)
            (bin_dir / name).chmod(0o755)
        # board.sh builds outside the checkout and adds the SDK token fragment, or none without one.
        self.env = {"PATH": f"{bin_dir}:{os.environ['PATH']}", "HOME": self.tmp,
                    "MUSE_BUILD_ROOT": str(Path(self.tmp, "builds")),
                    "MUSE_SDK_TOKEN_FRAGMENT": str(Path(self.tmp, "no-sdk-token"))}
        self.build = Path(self.tmp, "builds", "build-muse-waveshare-s3-175c")

    def board_sh(self, *args):
        return subprocess.run(["bash", str(self.root / "tools" / "muse" / "board.sh"), *args], cwd=self.tmp,
                              env=self.env, capture_output=True, text=True)

    def assertPrivateLog(self, path, text):
        self.assertTrue(path.is_file(), path)
        self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)
        self.assertIn(text, path.read_text())

    def test_a_build_logs_in_its_build_directory(self):
        p = self.board_sh("build", "s3")
        self.assertEqual(p.returncode, 1, p.stdout + p.stderr)
        log = self.build / "muse_build.log"
        self.assertPrivateLog(log, "fake idf.py")
        self.assertIn("main/app.c:1:1: error: fake failure", p.stdout)   # the errors, from the log
        self.assertIn(f"build log: {log}", p.stdout)                      # and where the rest is

    def test_a_flash_logs_in_its_build_directory(self):
        self.build.mkdir(parents=True)
        (self.build / "flash_args").write_text("--flash-mode dio\n0x0 bootloader/bootloader.bin\n"
                                               "0x10000 partition_table/partition-table.bin\n"
                                               "0x1d000 ota_data_initial.bin\n0x20000 muse-gadget.bin\n")
        (self.build / "muse-gadget.bin").write_bytes(b"app, no token")   # what flash checks, then writes
        p = self.board_sh("flash", "s3")
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertPrivateLog(self.build / "muse_flash.log", "Hash of data verified.")


if __name__ == "__main__":
    unittest.main()
