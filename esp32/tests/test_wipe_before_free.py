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

"""A secret's copy is wiped before it's freed, with a wipe the compiler keeps (mbedtls_platform_zeroize): a memset
right before free() is a dead store that an optimizing compiler (GCC and Clang at -O1 and up) removes, leaving the
text in freed memory."""
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SETTINGS = ROOT / 'components/muse/muse_settings_ui.c'
# A memset whose very next statement frees the same pointer, on the same line or the next.
WIPE_THEN_FREE = re.compile(r'\bmemset\s*\(\s*([\w\->.\[\]]+)\s*,\s*0\s*,[^;]*\);\s*'
                            r'(?:free|heap_caps_free|cJSON_free)\s*\(\s*\1\s*\)')

HARNESS = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mbedtls/platform_util.h"
typedef struct { int unused; } lv_event_t;
typedef struct { int unused; } lv_obj_t;
typedef void (*text_done_cb_t)(const char *text);
static lv_obj_t ta, back, *s_text_ta = &ta, *s_text_back = &back;
static text_done_cb_t s_text_done;
static char field[64] = "correct horse battery staple";
static const char *lv_textarea_get_text(lv_obj_t *o) { (void)o; return field; }
static void lv_textarea_set_text(lv_obj_t *o, const char *t) { (void)o; field[0] = t[0]; }
static void show(lv_obj_t *o) { (void)o; }
@CODE@
static void *s_copy;
static size_t s_len;
static int s_checked, s_left;
static void done(const char *text) { s_copy = (void *)text; s_len = strlen(text); }
void __real_free(void *p);
void __wrap_free(void *p)
{
    if (p && p == s_copy) {
        s_checked = 1;
        for (size_t i = 0; i < s_len; i++) s_left += ((unsigned char *)p)[i] != 0;
    }
    __real_free(p);
}
int main(void)
{
    s_text_done = done;
    on_text_ready(NULL);
    printf("checked %d left %d\n", s_checked, s_left);
    return 0;
}
'''


def function(source, signature):
    start = source.index(signature)
    return source[start:source.index('\n}\n', start) + 3]


class WipeBeforeFree(unittest.TestCase):
    def test_the_settings_text_copy_is_wiped_in_an_optimized_build(self):
        """The text field's copy (a Wi-Fi password, say), freed after the page took it, holds none of the text."""
        if not sys.platform.startswith('linux'):
            self.skipTest('needs the GNU linker (--wrap=free)')
        cc = shlex.split(os.environ.get('CC', 'cc'))
        if not shutil.which(cc[0]):
            self.skipTest(f'no C compiler ({cc[0]})')
        source = SETTINGS.read_text()
        code = function(source, 'static void close_text(void)\n{') + function(source, 'static void on_text_ready(')
        with tempfile.TemporaryDirectory() as directory:
            d = Path(directory)
            (d / 'harness.c').write_text(HARNESS.replace('@CODE@', code))
            # Optimized as the firmware is, and unsanitized: a sanitizer's memset keeps the dead store.
            build = subprocess.run([*cc, '-O2', '-std=gnu11', '-Wall', '-Werror', '-Wno-unused-function',
                                    '-I', str(ROOT / 'simulator/include'), str(d / 'harness.c'),
                                    '-Wl,--wrap=free', '-o', str(d / 'harness')], capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            run = subprocess.run([str(d / 'harness')], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertEqual(run.stdout.split(), ['checked', '1', 'left', '0'])

    def test_the_check_sees_a_wipe_and_free_on_one_line(self):
        self.assertTrue(WIPE_THEN_FREE.search('memset(value, 0, 2048); heap_caps_free(value);'))
        self.assertTrue(WIPE_THEN_FREE.search('memset(t, 0, strlen(t));\n        free(t);'))
        self.assertFalse(WIPE_THEN_FREE.search('mbedtls_platform_zeroize(t, n);\n        free(t);'))

    def test_no_memset_right_before_a_free_in_the_firmware(self):
        """No memset right before a free of the same block remains in components/ or main/."""
        sources = [p for d in ('components', 'main') for p in sorted((ROOT / d).rglob('*'))
                   if p.suffix in ('.c', '.cpp')]
        self.assertTrue(sources)
        found = []
        for p in sources:
            text = p.read_text(errors='replace')
            found += [f'{p.relative_to(ROOT)}:{text[:m.start()].count(chr(10)) + 1}' for m in WIPE_THEN_FREE.finditer(text)]
        self.assertEqual(found, [])


if __name__ == '__main__':
    unittest.main()
