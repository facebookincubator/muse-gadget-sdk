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

"""cJSON's printed text goes back through cJSON's own free (cJSON_free), never the heap's free() directly: the
firmware or a host can install hooks of their own (cJSON_InitHooks), whose free must get every block their
allocator gave out."""
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PRINT = re.compile(r'\b(\w+)\s*=\s*cJSON_Print(?:Unformatted|Buffered)?\s*\(')


def plain_frees(text):
    """(line, statement) for each printed text in `text` freed with free() or heap_caps_free(), within the function
    that printed it."""
    lines = text.splitlines()
    found = {}
    for i, line in enumerate(lines):
        m = PRINT.search(line)
        if not m:
            continue
        name = re.escape(m.group(1))
        wrong = re.compile(r'(?:(?<![\w.>])free|\bheap_caps_free)\s*\(\s*' + name + r'\s*\)')
        for j in range(i + 1, len(lines)):
            if lines[j].startswith('}'):   # the function's end
                break
            if wrong.search(lines[j]):
                found[j + 1] = lines[j].strip()
    return sorted(found.items())


class CJsonPrintFree(unittest.TestCase):
    def test_the_firmware_frees_cjson_s_printed_text_with_cjson_free(self):
        sources = [p for d in ('components', 'main') for p in sorted((ROOT / d).rglob('*'))
                   if p.suffix in ('.c', '.cpp')]
        self.assertTrue(sources)
        wrong = [f'{p.relative_to(ROOT)}:{n}: {s}' for p in sources
                 for n, s in plain_frees(p.read_text(errors='replace'))]
        self.assertEqual(wrong, [])

    def test_the_check_sees_a_plain_free(self):
        text = 'void f(void)\n{\n    char *t = cJSON_PrintUnformatted(r);\n    puts(t);\n    free(t);\n}\n'
        self.assertEqual(plain_frees(text), [(5, 'free(t);')])
        self.assertEqual(plain_frees(text.replace('free(t)', 'cJSON_free(t)')), [])


if __name__ == '__main__':
    unittest.main()
