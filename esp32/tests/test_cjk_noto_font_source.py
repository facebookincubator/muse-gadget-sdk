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

"""tools/muse/gen_cjk_noto_font.sh builds muse_font_cjk_noto_16.c only from the
Noto Sans SC file it pins: a download with other contents stops it before it
writes the font. Runs the script in a scratch tree with fake curl and npx on
PATH."""

from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "tools" / "muse" / "gen_cjk_noto_font.sh"

# Each writes its -o file: curl a "font" that isn't the pinned one, npx a font.c.
FAKE_CURL = '#!/bin/sh\nwhile [ $# -gt 0 ]; do [ "$1" = -o ] && out=$2; shift; done\nprintf "not the pinned font" > "$out"\n'
FAKE_NPX = '#!/bin/sh\nwhile [ $# -gt 0 ]; do [ "$1" = -o ] && out=$2; shift; done\nprintf "/* font */\\n" > "$out"\n'


@unittest.skipUnless(all(shutil.which(tool) for tool in ("sh", "python3", "shasum")), "needs sh, python3 and shasum")
class NotoFontSourceTest(unittest.TestCase):
    def test_a_different_download_writes_no_font(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tree = Path(tmp)
            (tree / "tools" / "muse").mkdir(parents=True)
            shutil.copy(SCRIPT, tree / "tools" / "muse" / SCRIPT.name)
            fonts = tree / "components" / "muse" / "fonts"
            fonts.mkdir(parents=True)
            bin_dir = tree / "bin"
            bin_dir.mkdir()
            for name, body in (("curl", FAKE_CURL), ("npx", FAKE_NPX)):
                (bin_dir / name).write_text(body)
                (bin_dir / name).chmod(0o755)
            p = subprocess.run(["sh", str(tree / "tools" / "muse" / SCRIPT.name)], capture_output=True, text=True,
                               env={"PATH": f"{bin_dir}:{os.environ['PATH']}", "HOME": tmp}, timeout=60)
            self.assertNotEqual(p.returncode, 0, p.stdout + p.stderr)
            self.assertIn("SHA-256", p.stderr)
            self.assertFalse((fonts / "muse_font_cjk_noto_16.c").exists())


if __name__ == "__main__":
    unittest.main()
