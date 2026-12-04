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
keeps 32 KB of main SRAM free, never takes the DMA reserve (main.c), and lets
a block in main SRAM shrink or grow by what still leaves the floor; without
PSRAM, or when PSRAM didn't start, main SRAM is LVGL's only heap and the UI
keeps allocating under that floor. A refused LVGL block aborts. A block moved
back to PSRAM is never looked at again."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components/muse"

# Three heaps as ESP-IDF has them: PSRAM, main SRAM (malloc()'s, DMA-capable)
# and the DMA reserve (main.c: no MALLOC_CAP_DEFAULT). A freed block's header
# stays readable and marked, and any heap call on it aborts, as heap
# poisoning does on a device.
HEAP = r"""
#pragma once
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define MALLOC_CAP_INTERNAL 4
#define MALLOC_CAP_DEFAULT 8
#define MALLOC_CAP_DMA 16
enum { H_MAIN, H_RESERVE, H_PSRAM };
static const unsigned fake_heap_caps[3] = {
    MALLOC_CAP_INTERNAL | MALLOC_CAP_DEFAULT | MALLOC_CAP_DMA | MALLOC_CAP_8BIT,
    MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT,
    MALLOC_CAP_SPIRAM | MALLOC_CAP_DEFAULT | MALLOC_CAP_8BIT,
};
extern size_t g_free[3];
#define FAKE_SLACK 4096   /* room every block has to grow in place */
typedef struct { unsigned magic, heap; size_t n; char pad[16]; } fake_blk_t;
static inline fake_blk_t *fake_hdr(void *p) { return (fake_blk_t *)p - 1; }
static inline fake_blk_t *fake_live(void *p)
{
    fake_blk_t *b = fake_hdr(p);
    if (b->magic != 0x11CE) {
        fprintf(stderr, "heap call on a freed block\n");
        abort();
    }
    return b;
}
static inline bool fake_fits(unsigned heap, unsigned caps) { return (fake_heap_caps[heap] & caps) == caps; }
static inline void *fake_take(size_t n, unsigned caps)
{
    for (unsigned h = 0; h < 3; h++) {
        if (fake_fits(h, caps) && n <= g_free[h]) {
            fake_blk_t *b = malloc(sizeof(*b) + n + FAKE_SLACK);
            g_free[h] -= n;
            *b = (fake_blk_t){ 0x11CE, h, n, { 0 } };
            return b + 1;
        }
    }
    return NULL;
}
static inline void heap_caps_free(void *p)
{
    if (!p) return;
    fake_blk_t *b = fake_live(p);
    g_free[b->heap] += b->n;
    b->magic = 0xDEAD;   /* kept, never handed out again */
}
static inline void *heap_caps_malloc(size_t n, unsigned caps) { return fake_take(n, caps); }
static inline size_t heap_caps_get_allocated_size(void *p) { return fake_live(p)->n; }
static inline void *heap_caps_realloc(void *p, size_t n, unsigned caps)
{
    if (!p) return fake_take(n, caps);
    fake_blk_t *b = fake_live(p);
    if (fake_fits(b->heap, caps) && n <= b->n + FAKE_SLACK && (n <= b->n || n - b->n <= g_free[b->heap])) {
        g_free[b->heap] = g_free[b->heap] + b->n - n;   /* in place */
        b->n = n;
        return p;
    }
    void *q = fake_take(n, caps);
    if (!q) return NULL;
    memcpy(q, p, b->n < n ? b->n : n);
    heap_caps_free(p);
    return q;
}
static inline size_t heap_caps_get_free_size(unsigned caps)
{
    size_t sum = 0;
    for (unsigned h = 0; h < 3; h++) sum += fake_fits(h, caps) ? g_free[h] : 0;
    return sum;
}
static inline void *fake_malloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_DEFAULT); }
static inline void *fake_realloc(void *p, size_t n) { return heap_caps_realloc(p, n, MALLOC_CAP_DEFAULT); }
#define malloc(n) fake_malloc(n)
#define realloc(p, n) fake_realloc(p, n)
"""

FAKES = {
    "esp_heap_caps.h": HEAP,
    "esp_memory_utils.h": "#pragma once\n#include <stdbool.h>\n"
                          "static inline bool esp_ptr_external_ram(const void *p) { return fake_hdr((void *)p)->heap == H_PSRAM; }\n",
    "esp_psram.h": "#pragma once\n#include <stdbool.h>\nextern bool g_psram;\n"
                   "static inline bool esp_psram_is_initialized(void) { return g_psram; }\n",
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
size_t g_free[3];
bool g_psram = CONFIG_SPIRAM;
#define KB 1024
int main(int argc, char **argv)
{
    const char *c = argv[1];
    /* PSRAM full throughout unless a case fills it; main.c reserves 64 KB only once PSRAM started. */
    g_free[H_RESERVE] = g_psram ? 64 * KB : 0;
    if (!strcmp(c, "below-floor") || !strcmp(c, "psram-not-started")) {   /* 20 KB of main SRAM free */
        if (!strcmp(c, "psram-not-started")) g_psram = false, g_free[H_RESERVE] = 0;
        g_free[H_MAIN] = 20 * KB;
        void *p = lv_malloc_core(512);
        void *q = lv_realloc_core(p, 1024);
        printf("malloc %s realloc %s\n", p ? "ok" : "null", q ? "ok" : "null");
    } else if (!strcmp(c, "reserve")) {   /* malloc()'s heaps can't hold it, the reserve can */
        g_free[H_MAIN] = 2 * KB;
        void *p = lv_malloc_core(4096);
        printf("malloc %s, reserve left %zu\n", p ? "ok" : "null", g_free[H_RESERVE]);
    } else if (!strcmp(c, "shrink")) {   /* a block in main SRAM, then main SRAM empties */
        g_free[H_MAIN] = 100 * KB;
        char *p = lv_malloc_core(3000);
        memset(p, 7, 3000);
        g_free[H_MAIN] = 0;
        char *q = lv_realloc_core(p, 2000);
        printf("shrink %s\n", q && q[1999] == 7 ? "ok" : "null");
    } else if (!strcmp(c, "grow")) {   /* a child array grows by 4 bytes with the floor and 64 bytes free */
        g_free[H_MAIN] = 100 * KB;
        char *p = lv_malloc_core(128);
        g_free[H_MAIN] = 32 * KB + 64;
        char *q = lv_realloc_core(p, 132);
        char *r = q ? lv_realloc_core(q, 132 + 128) : NULL;   /* past the floor */
        printf("grow %s, past the floor %s\n", q ? "ok" : "null", r ? "ok" : "null");
    } else if (!strcmp(c, "back-to-psram")) {   /* a block in main SRAM while PSRAM was full, then PSRAM has room */
        g_free[H_MAIN] = 100 * KB;
        char *p = lv_malloc_core(256);
        memset(p, 9, 256);
        g_free[H_PSRAM] = 1024 * KB;
        char *q = lv_realloc_core(p, 512);
        printf("moved %s\n", q && fake_hdr(q)->heap == H_PSRAM && q[255] == 9 ? "to psram" : "nowhere");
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

    def test_main_sram_only_boards_keep_allocating(self):
        self.assertIn("malloc ok realloc ok", self.run_case(0, "below-floor"))
        self.assertIn("malloc ok realloc ok", self.run_case(1, "psram-not-started"))

    def test_psram_boards_keep_the_floor(self):
        self.assertIn("malloc null realloc null", self.run_case(1, "below-floor"))

    def test_never_takes_the_dma_reserve(self):
        self.assertIn(f"reserve left {64 * 1024}", self.run_case(1, "reserve"))

    def test_a_block_in_main_sram_shrinks_and_grows_by_what_fits(self):
        self.assertIn("shrink ok", self.run_case(1, "shrink"))
        self.assertIn("grow ok, past the floor null", self.run_case(1, "grow"))

    def test_a_block_moved_back_to_psram_is_left_alone(self):
        self.assertIn("moved to psram", self.run_case(1, "back-to-psram"))


if __name__ == "__main__":
    unittest.main()
