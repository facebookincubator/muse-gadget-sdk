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

"""The SDK token's own file in tools/board.sh and tools/muse/board.sh (README.md, Build).

It goes last in a build's defaults when it's there and not at all when it isn't; a build directory keeps the token it
was configured with, so the helpers drop one that isn't the file's (with ESP-IDF's "# default:" mark) and leave the
sdkconfig alone when it is; and the token never shows in what they print or log. Copies of the helpers run with a
stand-in idf.py that records the defaults it was given and the token line of the sdkconfig it found, and prints the
token, as ESP-IDF can.
"""

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TOKEN = "mgst_" + "A" * 42 + "E"   # made up, in the real form
OLD = "mgst_" + "B" * 42 + "E"
HELPERS = (("tools/board.sh", ["devkit", "build"], "build-devkit"),
           ("tools/muse/board.sh", ["build", "s3"], "build-muse-waveshare-s3-175c"))
IDF = """#!/bin/sh
for a in "$@"; do
  case $a in
    -DSDKCONFIG_DEFAULTS=*) printf '%s\\n' "${a#-DSDKCONFIG_DEFAULTS=}" > "$IDF_DEFAULTS" ;;
    -DSDKCONFIG=*) cfg=${a#-DSDKCONFIG=} ;;
  esac
done
{ grep '^CONFIG_GADGET_SDK_TOKEN=' "$cfg" 2>/dev/null || echo none; } > "$IDF_SEEN"
echo "warning: line 1: CONFIG_GADGET_SDK_TOKEN=\\"$IDF_ECHO\\" set twice"
echo "error: $IDF_ECHO" >&2
"""


class SdkTokenFile(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.proj = self.tmp / "sdk" / "esp32"
        for helper, _, _ in HELPERS:
            (self.proj / helper).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(ROOT / helper, self.proj / helper)
        stubs = self.tmp / "stubs"
        stubs.mkdir()
        (stubs / "idf.py").write_text(IDF)
        (stubs / "idf.py").chmod(0o755)
        self.home = self.tmp / "home"
        self.file = self.home / ".config" / "muse-gadgets" / "sdkconfig.sdk_token"
        self.env = {**os.environ, "PATH": f"{stubs}:{os.environ['PATH']}", "HOME": str(self.home), "IDF_EXPORT": "",
                    "IDF_DEFAULTS": str(self.tmp / "defaults"), "IDF_SEEN": str(self.tmp / "seen"), "IDF_ECHO": TOKEN}
        self.env.pop("MUSE_SDK_TOKEN_FRAGMENT", None)

    def put_file(self, token=TOKEN):
        self.file.parent.mkdir(parents=True, exist_ok=True)
        self.file.write_text(f'CONFIG_GADGET_SDK_TOKEN="{token}"\n')

    def kept(self, build, text):
        """A build directory configured before, its sdkconfig holding text."""
        (self.proj / build).mkdir(parents=True, exist_ok=True)
        (self.proj / build / "sdkconfig").write_text(text)
        return self.proj / build / "sdkconfig"

    def run_helper(self, helper, args):
        r = subprocess.run(["bash", str(self.proj / helper), *args], cwd=self.tmp, env=self.env, capture_output=True,
                           text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return r, (self.tmp / "defaults").read_text().strip(), (self.tmp / "seen").read_text().strip()

    def test_the_file_goes_last_in_the_defaults_when_its_there(self):
        self.put_file()
        for helper, args, _ in HELPERS:
            with self.subTest(helper=helper):
                _, defaults, _ = self.run_helper(helper, args)
                self.assertEqual(defaults.split(";")[-1], str(self.file))

    def test_a_build_without_the_file_gets_no_token(self):
        for helper, args, build in HELPERS:
            with self.subTest(helper=helper):
                self.kept(build, f'CONFIG_IDF_TARGET="esp32s3"\nCONFIG_GADGET_SDK_TOKEN="{OLD}"\n')
                _, defaults, seen = self.run_helper(helper, args)
                self.assertNotIn("sdk_token", defaults)
                self.assertEqual(seen, "none")   # the kept one went: ESP-IDF fills in no token

    def test_a_changed_file_replaces_the_token_a_build_directory_kept(self):
        self.put_file()
        for helper, args, build in HELPERS:
            with self.subTest(helper=helper):
                self.kept(build, f'CONFIG_GADGET_SDK_TOKEN="{OLD}"\n')
                _, defaults, seen = self.run_helper(helper, args)
                self.assertEqual(seen, "none")
                self.assertTrue(defaults.endswith(str(self.file)))

    def test_a_build_directory_holding_the_files_token_is_left_alone(self):
        # (rewriting its sdkconfig would reconfigure and rebuild everything)
        self.put_file()
        for helper, args, build in HELPERS:
            with self.subTest(helper=helper):
                cfg = self.kept(build, f'CONFIG_IDF_TARGET="esp32s3"\nCONFIG_GADGET_SDK_TOKEN="{TOKEN}"\n')
                os.utime(cfg, (1_000_000_000, 1_000_000_000))
                before = cfg.read_bytes()
                self.run_helper(helper, args)
                self.assertEqual(cfg.read_bytes(), before)
                self.assertEqual(cfg.stat().st_mtime, 1_000_000_000)

    def test_the_token_lines_default_mark_goes_with_it_and_no_other(self):
        self.put_file()
        for helper, args, build in HELPERS:
            with self.subTest(helper=helper):
                cfg = self.kept(build, '# default:\nCONFIG_GADGET_SDK_TOKEN=""\n# default:\nCONFIG_GADGET_SDK_TOKEN_WARN=y\n'
                                       'CONFIG_MUSE_BENCH=y\n')
                self.run_helper(helper, args)
                self.assertEqual(cfg.read_text(), '# default:\nCONFIG_GADGET_SDK_TOKEN_WARN=y\nCONFIG_MUSE_BENCH=y\n')

    def test_the_token_never_shows_in_their_output_or_log(self):
        self.put_file()
        for helper, args, build in HELPERS:
            with self.subTest(helper=helper):
                r, _, _ = self.run_helper(helper, args)
                log = self.proj / build / "muse_build.log"   # (tools/muse/board.sh's, which it prints lines of)
                seen = r.stdout + r.stderr + (log.read_text() if log.exists() else "")
                self.assertNotIn(TOKEN, seen)
                self.assertIn("mgst_<masked>", seen)   # what idf.py printed came through, masked


if __name__ == "__main__":
    unittest.main()
