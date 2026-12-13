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

"""The bench's timed call (console call.at=DELAY_S,LEN_S, muse_call_at.h): no committed image arms it at boot."""

from __future__ import annotations

import subprocess
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class MuseCallAtTest(unittest.TestCase):
    def test_no_committed_config_arms_a_call(self) -> None:
        # The boot arm is for one local bench image: no committed sdkconfig, overlay or defaults file sets it.
        files = subprocess.run(["git", "ls-files"], cwd=ROOT, capture_output=True, text=True, check=True).stdout
        hits = []
        for f in files.split():
            if "sdkconfig" not in Path(f).name:
                continue
            for line in (ROOT / f).read_text(errors="replace").splitlines():
                if line.strip().startswith("CONFIG_MUSE_CALL_AT_BOOT=") and line.strip() != 'CONFIG_MUSE_CALL_AT_BOOT=""':
                    hits.append(f"{f}: {line.strip()}")
        self.assertEqual(hits, [])


if __name__ == "__main__":
    unittest.main()
