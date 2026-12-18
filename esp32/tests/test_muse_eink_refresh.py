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

from pathlib import Path
import os, shlex, subprocess, tempfile, unittest
import sys
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402
ROOT = Path(__file__).resolve().parents[1]

class MuseEinkRefreshTest(unittest.TestCase):
    def test_board_refresh_contract(self):
        ui = (ROOT / "components/muse/eink/muse_eink_ui.cpp").read_text()

        def section(start, end):
            begin = ui.index(start)
            return ui[begin:ui.index(end, begin)]

        with tempfile.TemporaryDirectory() as directory:
            out = Path(directory)
            (out / "eink_whole_refresh.inc").write_text(
                section("/* A refresh that redraws the whole panel", "/* An image in four grays"))
            (out / "eink_present.inc").write_text(section("static void present(void)", "static void draw("))
            for name in ("EInkDisplay.h", "esp_log.h", "esp_timer.h"):
                (out / name).write_text("#pragma once\n")
            for malloc, calloc in (("malloc(n)", "calloc(n, m)"), ("nullptr", "nullptr")):
                (out / "esp_heap_caps.h").write_text(f"""#pragma once
#define MALLOC_CAP_SPIRAM 0
static void *heap_caps_malloc(size_t n, int) {{ (void)n; return {malloc}; }}
static void *heap_caps_calloc(size_t n, size_t m, int) {{ (void)n; (void)m; return {calloc}; }}
static void heap_caps_free(void *p) {{ free(p); }}
""")
                binary = out / "refresh"
                result = subprocess.run([
                    *shlex.split(os.environ.get("CXX", "c++")), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    *sanitizer_flags("-fno-sanitize-recover=all"), "-I", str(out),
                    "-I", str(ROOT / "components/muse"),
                    str(ROOT / "tests/muse_eink_refresh_harness.cpp"), "-o", str(binary),
                ], capture_output=True, text=True, timeout=120)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=15)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
