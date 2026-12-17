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

"""The UI simulator's test harnesses keep their asserts in every build type: a Release build (-DNDEBUG) compiles
assert() out, which drops each check and every call made inside one (an avatar harness started the UI inside an
assert, so a Release build never built the screen and crashed)."""
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ASSERT_USE = re.compile(r'\bassert\s*\(')
ASSERT_H = re.compile(r'^\s*#\s*include\s*<(?:assert\.h|cassert)>', re.M)
INCLUDE = re.compile(r'^\s*#\s*include\b', re.M)
UNDEF = re.compile(r'^\s*#\s*undef\s+NDEBUG\b', re.M)


def keeps_asserts(text):
    """True when the file undefines NDEBUG before its first include (so no header brings assert.h in first)."""
    undef, first = UNDEF.search(text), INCLUDE.search(text)
    return bool(undef) and (not first or undef.start() < first.start())


class SimHarnessAsserts(unittest.TestCase):
    def test_every_simulator_harness_keeps_its_asserts(self):
        harnesses = [p for p in sorted((ROOT / 'simulator/tests').rglob('*')) if p.suffix in ('.c', '.cpp')]
        users = [p for p in harnesses if ASSERT_USE.search(p.read_text(errors='replace'))]
        self.assertTrue(users)
        dropped = [str(p.relative_to(ROOT)) for p in users if not keeps_asserts(p.read_text(errors='replace'))]
        self.assertEqual(dropped, [])

    def test_the_check_sees_a_harness_that_drops_them(self):
        self.assertFalse(keeps_asserts('#include <assert.h>\nint main(void) { assert(start() == 0); }\n'))
        self.assertFalse(keeps_asserts('#include "x.h"\n#undef NDEBUG\n#include <assert.h>\n'))
        self.assertTrue(keeps_asserts('/* c */\n#undef NDEBUG\n#include <assert.h>\n#include "x.h"\n'))


if __name__ == '__main__':
    unittest.main()
