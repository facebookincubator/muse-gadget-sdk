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

"""muse_chat_start's cJSON hooks: its PSRAM allocator by default; the host's own once it called
muse_chat_keep_json_hooks (a host whose free wipes each block keeps it, muse_chat.h)."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_cjson import cjson_dir, cjson_source  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
SESSION = ROOT / 'components/muse/muse_chat_session.cpp'

# The hooks' code as muse_chat_session.cpp has it, between its own markers, against counting allocators.
HARNESS = r'''
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "cJSON.h"
static int s_sdk_allocs, s_host_allocs, s_sdk_frees, s_host_frees;
static void *json_alloc(size_t n) { s_sdk_allocs++; return malloc(n); }
static void heap_caps_free(void *p) { s_sdk_frees++; free(p); }
static void *host_alloc(size_t n) { s_host_allocs++; return malloc(n); }
static void host_free(void *p) { s_host_frees++; free(p); }
@HOOKS@
int main(int argc, char **argv)
{
    bool keep = argc > 1 && !strcmp(argv[1], "keep");
    cJSON_Hooks host = { host_alloc, host_free };
    cJSON_InitHooks(&host);   /* the host's, before anything else ran */
    if (keep) muse_chat_keep_json_hooks();
    json_hooks_install();     /* what muse_chat_start does */
    cJSON_Delete(cJSON_CreateString("x"));
    printf("sdk %d %d host %d %d\n", s_sdk_allocs, s_sdk_frees, s_host_allocs, s_host_frees);
    return 0;
}
'''


def function(source, signature):
    start = source.index(signature)
    return source[start:source.index('\n}\n', start) + 3]


class ChatJsonHooks(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        source = SESSION.read_text()
        start = source.index('static bool s_keep_json_hooks;')
        end = source.index('\n}\n', source.index('static void json_hooks_install(void)')) + 3
        (out / 'hooks.cpp').write_text(HARNESS.replace('@HOOKS@', source[start:end]))
        cxx = shlex.split(os.environ.get('CXX', 'c++'))
        cc = shlex.split(os.environ.get('CC', 'cc'))
        json = cjson_dir()
        for command in (
            [*cc, '-std=gnu11', '-O2', '-c', *cjson_source(json), '-o', str(out / 'cjson.o')],
            [*cxx, '-std=gnu++17', '-O2', '-Wall', '-Werror', '-I', str(json), str(out / 'hooks.cpp'),
             str(out / 'cjson.o'), '-o', str(out / 'hooks')],
        ):
            result = subprocess.run(command, capture_output=True, text=True)
            if result.returncode:
                raise AssertionError(result.stdout + result.stderr)
        cls.binary = out / 'hooks'

    def counts(self, *args):
        result = subprocess.run([str(self.binary), *args], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        _, sdk_allocs, sdk_frees, _, host_allocs, host_frees = result.stdout.split()
        return (int(sdk_allocs), int(sdk_frees)), (int(host_allocs), int(host_frees))

    def test_default_installs_its_own_allocator(self):
        sdk, host = self.counts()
        self.assertGreater(sdk[0], 0)
        self.assertEqual(sdk[0], sdk[1])   # each block it allocated, it frees
        self.assertEqual(host, (0, 0))

    def test_a_host_that_keeps_its_hooks_keeps_them(self):
        sdk, host = self.counts('keep')
        self.assertEqual(sdk, (0, 0))
        self.assertGreater(host[0], 0)
        self.assertEqual(host[0], host[1])   # the host's free (one that wipes, say) gets every block

    def test_muse_chat_start_installs_the_hooks_only_through_that_code(self):
        # The start goes through json_hooks_install(), and nothing else in the session sets cJSON's hooks.
        source = SESSION.read_text()
        start = function(source, 'extern "C" void muse_chat_start(void)')
        self.assertIn('json_hooks_install();', start)
        self.assertEqual(len(re.findall(r'\bcJSON_InitHooks\s*\(', source)), 1)
        self.assertIn('cJSON_InitHooks', function(source, 'static void json_hooks_install(void)'))


if __name__ == '__main__':
    unittest.main()
