/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * LVGL allocator: widgets and styles live in PSRAM. With the C library malloc,
 * ESP-IDF puts every allocation under 16 KB in internal RAM, and a few hundred
 * settings widgets would starve Wi-Fi and the display's DMA bounce buffers.
 */
#include <stdbool.h>
#include <stdlib.h>

#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "lvgl.h"   /* LVGL 9.6 declares the lv_*_core hooks in its public lv_mem.h */
#include "sdkconfig.h"
#if CONFIG_SPIRAM
#include "esp_psram.h"
#endif

#define LV_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)

void lv_mem_init(void)
{
}

void lv_mem_deinit(void)
{
}

lv_mem_pool_t lv_mem_add_pool(void *mem, size_t bytes)
{
    LV_UNUSED(mem);
    LV_UNUSED(bytes);
    return NULL;
}

void lv_mem_remove_pool(lv_mem_pool_t pool)
{
    LV_UNUSED(pool);
}

#if CONFIG_SPIRAM
/* Main SRAM kept free when a block falls back to it: Wi-Fi and the DMA
 * bounce buffers live there (the note at the top of this file). The same
 * floor the H.264 hot allocator keeps (MUSE_VDEC_HOT_FLOOR). Counted as they
 * see it: DMA-capable and malloc()'s, so not the DMA reserve (main.c), RTC/LP
 * RAM or the P4's scratchpad. A block falls back to malloc()'s heaps. Without
 * PSRAM (or when it didn't start: CONFIG_SPIRAM_IGNORE_NOTFOUND) main SRAM is
 * LVGL's only heap, so no floor: a refused block is an LVGL assert, which
 * aborts (LV_ASSERT_HANDLER, CMakeLists.txt). */
#define LV_INTERNAL_FLOOR (32 * 1024)
#define LV_INTERNAL_CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_DEFAULT | MALLOC_CAP_8BIT)
#define LV_FLOOR_CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_DEFAULT | MALLOC_CAP_DMA)

/* Whether main SRAM keeps the floor once a block takes grow more bytes of it
 * (0: a block in it shrinks, or stays). */
static bool lv_internal_has_room(size_t grow)
{
    if (!grow || !esp_psram_is_initialized()) {
        return true;
    }
    size_t left = heap_caps_get_free_size(LV_FLOOR_CAPS);
    return left >= LV_INTERNAL_FLOOR && left - LV_INTERNAL_FLOOR >= grow;
}
#endif

void *lv_malloc_core(size_t size)
{
    void *p = heap_caps_malloc(size, LV_CAPS);
#if CONFIG_SPIRAM
    if (!p && lv_internal_has_room(size)) {
        p = heap_caps_malloc(size, LV_INTERNAL_CAPS);
    }
    return p;
#else
    return p ? p : malloc(size);
#endif
}

void *lv_realloc_core(void *p, size_t new_size)
{
    void *q = heap_caps_realloc(p, new_size, LV_CAPS);
#if CONFIG_SPIRAM
    if (q) {
        return q;   /* (p may be gone: moved to PSRAM) */
    }
    /* PSRAM couldn't take it, and p is as it was. A block already in main
     * SRAM costs it only what it grows by (nothing when it shrinks); one in
     * PSRAM, all of it. NULL leaves p untouched, as a failed realloc does. */
    size_t old = p && !esp_ptr_external_ram(p) ? heap_caps_get_allocated_size(p) : 0;
    return lv_internal_has_room(new_size > old ? new_size - old : 0) ? heap_caps_realloc(p, new_size, LV_INTERNAL_CAPS)
                                                                     : NULL;
#else
    return q ? q : realloc(p, new_size);
#endif
}

void lv_free_core(void *p)
{
    heap_caps_free(p);
}

void lv_mem_monitor_core(lv_mem_monitor_t *mon_p)
{
    LV_UNUSED(mon_p);
}

lv_result_t lv_mem_test_core(void)
{
    return LV_RESULT_OK;
}
