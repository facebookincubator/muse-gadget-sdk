#!/usr/bin/env python3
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
"""LVGL's allocator (muse_lv_mem.c) when a block misses PSRAM: with PSRAM it
keeps 32 KB of main SRAM free, never takes the DMA reserve (main.c), and still
lets a block in main SRAM shrink; without PSRAM main SRAM is LVGL's only heap,
so the UI keeps allocating under that floor. A refused LVGL block aborts."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components/muse"

# PSRAM is full. g_default_free: the heaps malloc() uses; g_reserve_free: the
# DMA reserve, a heap without MALLOC_CAP_DEFAULT. Blocks carry their size.
HEAP = r"""
#pragma once
#include <stdlib.h>
#include <string.h>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define MALLOC_CAP_INTERNAL 4
#define MALLOC_CAP_DEFAULT 8
extern size_t g_default_free, g_reserve_free, g_reserve_taken;
static inline void *fake_take(size_t n, unsigned c) {
    if (c & MALLOC_CAP_SPIRAM) return NULL;
    if (n > g_default_free) {
        if ((c & MALLOC_CAP_DEFAULT) || n > g_reserve_free) return NULL;
        g_reserve_free -= n; g_reserve_taken += n;
    } else {
        g_default_free -= n;
    }
    size_t *h = malloc(n + 16);
    *h = n;
    return (char *)h + 16;
}
static inline size_t heap_caps_get_allocated_size(void *p) { return *(size_t *)((char *)p - 16); }
static inline void heap_caps_free(void *p) {
    if (!p) return;
    g_default_free += heap_caps_get_allocated_size(p);
    free((char *)p - 16);
}
static inline void *heap_caps_malloc(size_t n, unsigned c) { return fake_take(n, c); }
static inline void *heap_caps_realloc(void *p, size_t n, unsigned c) {
    if (c & MALLOC_CAP_SPIRAM) return NULL;
    size_t old = p ? heap_caps_get_allocated_size(p) : 0;
    if (p && n <= old) {   /* in place */
        *(size_t *)((char *)p - 16) = n;
        g_default_free += old - n;
        return p;
    }
    void *q = fake_take(n, c);
    if (q && p) { memcpy(q, p, old); heap_caps_free(p); }
    return q;
}
static inline size_t heap_caps_get_free_size(unsigned c) {
    return g_default_free + ((c & MALLOC_CAP_DEFAULT) ? 0 : g_reserve_free);
}
static inline void *fake_malloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_DEFAULT); }
static inline void *fake_realloc(void *p, size_t n) { return heap_caps_realloc(p, n, MALLOC_CAP_DEFAULT); }
#define malloc(n) fake_malloc(n)
#define realloc(p, n) fake_realloc(p, n)
"""

FAKES = {
    "esp_heap_caps.h": HEAP,
    "esp_memory_utils.h": "#pragma once\n#include <stdbool.h>\nstatic inline bool esp_ptr_external_ram(const void *p) { (void)p; return false; }\n",
    "lvgl.h": "#pragma once\n#include <stddef.h>\ntypedef void *lv_mem_pool_t;\ntypedef struct { int unused; } lv_mem_monitor_t;\n"
              "typedef enum { LV_RESULT_INVALID, LV_RESULT_OK } lv_result_t;\n#define LV_UNUSED(x) ((void)(x))\n",
    "src/stdlib/lv_mem.h": "#pragma once\n",
    "sdkconfig.h": "#pragma once\n",
}

HARNESS = r"""
#include <stdio.h>
#include <string.h>
void *lv_malloc_core(size_t size);
void *lv_realloc_core(void *p, size_t new_size);
size_t g_default_free, g_reserve_free, g_reserve_taken;
int main(int argc, char **argv)
{
    g_reserve_free = CONFIG_SPIRAM ? 64 * 1024 : 0;   /* main.c reserves it only with PSRAM */
    if (!strcmp(argv[1], "below-floor")) {   /* 20 KB free: under the 32 KB floor */
        g_default_free = 20 * 1024;
        void *p = lv_malloc_core(512);
        void *q = lv_realloc_core(p, 1024);
        printf("malloc %s realloc %s\n", p ? "ok" : "null", q ? "ok" : "null");
    } else if (!strcmp(argv[1], "reserve")) {   /* malloc()'s heaps can't hold it, the reserve can */
        g_default_free = 2 * 1024;
        void *p = lv_malloc_core(4096);
        printf("malloc %s, reserve taken %zu\n", p ? "ok" : "null", g_reserve_taken);
    } else if (!strcmp(argv[1], "shrink")) {   /* a block in main SRAM, then free RAM drops under the floor */
        g_default_free = 100 * 1024;
        char *p = lv_malloc_core(3000);
        memset(p, 7, 3000);
        g_default_free = g_reserve_free = 0;
        char *q = lv_realloc_core(p, 2000);
        printf("shrink %s\n", q && q[1999] == 7 ? "ok" : "null");
    }
    return 0;
}
"""


class LvMemFloor(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cc = shutil.which("cc") or shutil.which("clang")
        if not cc:
            raise unittest.SkipTest("no C compiler")
        cls.tmp = Path(tempfile.mkdtemp(prefix="lv_mem_floor_"))
        for name, text in FAKES.items():
            (cls.tmp / name).parent.mkdir(parents=True, exist_ok=True)
            (cls.tmp / name).write_text(text)
        (cls.tmp / "harness.c").write_text(HARNESS)
        cls.exe = {}
        for spiram in (0, 1):
            exe = cls.tmp / f"harness{spiram}"
            subprocess.run([cc, "-O1", "-g", f"-DCONFIG_SPIRAM={spiram}", "-include", str(cls.tmp / "esp_heap_caps.h"),
                            "-I", str(cls.tmp), str(cls.tmp / "harness.c"), str(MUSE / "muse_lv_mem.c"), "-o", str(exe)],
                           check=True)
            cls.exe[spiram] = exe

    @classmethod
    def tearDownClass(cls) -> None:
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def run_case(self, spiram: int, case: str) -> str:
        r = subprocess.run([str(self.exe[spiram]), case], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return r.stdout

    def test_no_psram_board_keeps_allocating(self):
        self.assertIn("malloc ok realloc ok", self.run_case(0, "below-floor"))
        self.assertIn("malloc null realloc null", self.run_case(1, "below-floor"))

    def test_never_takes_the_dma_reserve(self):
        self.assertIn("reserve taken 0", self.run_case(1, "reserve"))

    def test_a_block_in_main_sram_shrinks(self):
        self.assertIn("shrink ok", self.run_case(1, "shrink"))


if __name__ == "__main__":
    unittest.main()
