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

"""cJSON's printed text goes back through cJSON's own free (cJSON_free), never the heap's free() directly, wherever
it ends up: the firmware or a host can install hooks of their own (cJSON_InitHooks), whose free must get every block
their allocator gave out."""
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FREE = r'(?:(?<![\w.>])free|\bheap_caps_free)\s*\(\s*{}\s*\)'
TERNARY = r'(?:[^;=?]*\?\s*)?'   # x = ok ? made(...) : NULL


def functions(text):
    """(name, first line, body lines) for each top-level function definition in `text`."""
    lines = text.splitlines()
    out = []
    i = 0
    while i < len(lines):
        m = re.match(r'^[A-Za-z_][\w\s\*]*?\b(\w+)\s*\([^;]*$', lines[i])
        if m and not lines[i].startswith(('#', ' ', '\t')) and m.group(1) not in ('if', 'while', 'for', 'switch'):
            j = i
            while j < len(lines) and not lines[j].startswith('}'):
                j += 1
            out.append((m.group(1), i, lines[i:j + 1]))
            i = j
        i += 1
    return out


def producers(texts):
    """Functions whose result is cJSON-allocated text, and those that hand it out through a char ** argument (its
    index): cJSON_Print*, and any function returning, or storing through its argument, what one of them gave."""
    returned, through = {'cJSON_PrintUnformatted', 'cJSON_Print', 'cJSON_PrintBuffered'}, {}
    funcs = [f for t in texts for f in functions(t)]
    changed = True
    while changed:
        changed = False
        made = r'(?:' + '|'.join(sorted(map(re.escape, returned))) + r')\s*\('
        for name, _, body in funcs:
            text = '\n'.join(body)
            held = set(re.findall(r'\b(\w+)\s*=\s*' + TERNARY + made, text))
            if name not in returned and (re.search(r'\breturn\s+' + made, text) or any(
                    re.search(r'\breturn\s+' + re.escape(v) + r'\s*;', text) for v in held)):
                returned.add(name)
                changed = True
            params = re.findall(r'char\s*\*\*\s*(\w+)', body[0])
            for k, param in enumerate(params):
                if name not in through and re.search(r'\*\s*' + param + r'\s*=\s*' + made, text):
                    signature = body[0][body[0].index('('):]
                    through[name] = [a.strip() for a in signature.strip('(){ ').split(',')].index(
                        next(a.strip() for a in signature.strip('(){ ').split(',') if param in a))
                    changed = True
    return returned, through


def plain_frees(text, returned=None, through=None):
    """(line, statement) for each piece of cJSON-allocated text in `text` freed with free() or heap_caps_free():
    held in a local and freed in the same function, or kept in a static (s_...) and freed anywhere in the file."""
    if returned is None:
        returned, through = producers([text])
    made = r'(?:' + '|'.join(sorted(map(re.escape, returned))) + r')\s*\('
    found = {}
    lines = text.splitlines()
    statics = set()
    for name, first, body in functions(text):
        held = set()
        for k, line in enumerate(body):
            for v in re.findall(r'\b(\w+)\s*=\s*' + TERNARY + made, line):
                (statics if v.startswith('s_') else held).add(v)
            for f, index in through.items():
                for args in re.findall(r'\b' + re.escape(f) + r'\s*\(([^;]*)\)', line):
                    parts = [a.strip() for a in args.split(',')]
                    if index < len(parts) and parts[index].startswith('&'):
                        held.add(parts[index][1:])
            for v in held:
                if re.search(FREE.format(re.escape(v)), line):
                    found[first + k + 1] = line.strip()
    for v in statics:
        for n, line in enumerate(lines):
            if re.search(FREE.format(re.escape(v)), line):
                found[n + 1] = line.strip()
    return sorted(found.items())


class CJsonPrintFree(unittest.TestCase):
    def test_the_firmware_frees_cjson_s_text_with_cjson_free(self):
        sources = [p for d in ('components', 'main') for p in sorted((ROOT / d).rglob('*'))
                   if p.suffix in ('.c', '.cpp')]
        self.assertTrue(sources)
        texts = {p: p.read_text(errors='replace') for p in sources}
        returned, through = producers(texts.values())
        for name in ('status_plain_json', 'link_pairing_encrypt_status', 'link_pairing_encrypt_json',
                     'wrap_result_json', 'error_report_pending_json'):
            self.assertIn(name, returned)   # the text they hand out is cJSON's, so is found where it's freed
        self.assertIn('link_pairing_handle_client_hello', through)
        wrong = [f'{p.relative_to(ROOT)}:{n}: {s}' for p, t in texts.items()
                 for n, s in plain_frees(t, returned, through)]
        self.assertEqual(wrong, [])

    def test_the_control_slot_holds_only_cjson_s_text(self):
        """Registration, results, heartbeats, pings and error reports share one slot, freed one way: each is from
        cJSON's allocator."""
        source = (ROOT / 'main/noise_control.cpp').read_text()
        clear = source[source.index('static void clear_pending_json_body('):]
        self.assertIn('cJSON_free(body.json);', clear[:clear.index('\n}\n')])
        register = source[source.index('static char *build_register_json('):]
        register = register[:register.index('\n}\n')]
        self.assertNotRegex(register, r'(?<![\w])(?:malloc|free)\s*\(')
        for slot in re.findall(r'control_tx = \{(\w+),', source):
            fills = re.findall(r'\b' + slot + r'\s*=\s*(\w+)\s*\(', source)
            self.assertTrue(fills)
            for fill in fills:
                self.assertNotIn(fill, ('strdup', 'malloc', 'calloc', 'strndup'), slot)

    def test_the_check_sees_a_plain_free(self):
        text = ('static char *made(void)\n{\n    char *t = cJSON_PrintUnformatted(r);\n    return t;\n}\n'
                'void f(void)\n{\n    char *u = made();\n    puts(u);\n    free(u);\n}\n'
                'void g(char **out)\n{\n    *out = cJSON_PrintUnformatted(r);\n}\n'
                'void h(void)\n{\n    char *v = NULL;\n    g(&v);\n    free(v);\n}\n')
        self.assertEqual(plain_frees(text), [(10, 'free(u);'), (20, 'free(v);')])
        self.assertEqual(plain_frees(text.replace('free(', 'cJSON_free(')), [])


if __name__ == '__main__':
    unittest.main()
