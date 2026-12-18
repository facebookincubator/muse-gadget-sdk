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

"""components/muse/sdkconfig.rename: each old option name maps to an option Kconfig still has.

ESP-IDF reads a component's sdkconfig.rename and takes an old name in an sdkconfig or a defaults file for the new one,
so a renamed option keeps an existing configuration. That holds only while the new name is a live option and the old
one is no longer one.
"""

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MUSE = ROOT / "components" / "muse"


def renames():
    pairs = []
    for line in (MUSE / "sdkconfig.rename").read_text().splitlines():
        line = line.split("#", 1)[0].strip()
        if line:
            old, new = line.split()
            pairs.append((old, new))
    return pairs


class SdkconfigRename(unittest.TestCase):
    def test_each_old_name_maps_to_a_live_option(self):
        options = set(re.findall(r"^\s*(?:menu)?config\s+([A-Z0-9_]+)", (MUSE / "Kconfig").read_text(), re.M))
        self.assertTrue(renames())
        for old, new in renames():
            self.assertTrue(old.startswith("CONFIG_") and new.startswith("CONFIG_"), (old, new))
            self.assertIn(new[len("CONFIG_"):], options, f"{old} maps to {new}, which Kconfig doesn't define")
            self.assertNotIn(old[len("CONFIG_"):], options, f"{old} is still an option of its own")


if __name__ == "__main__":
    unittest.main()
