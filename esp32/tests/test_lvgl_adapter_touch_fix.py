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
"""esp_lvgl_adapter's interrupt-mode touch read, fixed at build time
(cmake/esp_lvgl_adapter_fix.cmake, muse_lvgl_adapter_touch_fix_text).

In espressif/esp_lvgl_adapter 0.6.4's interrupt mode, lvgl_touch_read() reads
the controller only when its ISR has signalled touch_sem, and otherwise returns
the last state again. A finger lift reported with no interrupt (or a missed
one) leaves the input device pressed until the next touch's interrupt.

This runs the build's own edit (`cmake -P`) on upstream's read function
(tests/vectors/esp_lvgl_adapter/touch_read_0.6.4.c, verbatim) plus the
file-local context struct fields it adds, and verifies:
  1. rest, touch-down with interrupt, lift with no interrupt, rest after lift;
  2. on both esp_lcd_touch_read_data() and custom_touch_read, an isolated
     forced ESP_ERR_NOT_FINISHED keeps state, skips get_data, and keeps polling
     so a no-INT lift is caught, while 3 consecutive ESP_ERR_NOT_FINISHED
     returns or any other error (ESP_ERR_INVALID_RESPONSE, ESP_FAIL) keep
     state, skip get_data, and pause forced reads until the next
     interrupt-signalled read clears the flag.
"""
import json
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from host_sanitizers import sanitizer_flags

ROOT = Path(__file__).resolve().parents[1]
FIX = ROOT / "cmake/esp_lvgl_adapter_fix.cmake"
VECTOR = ROOT / "tests/vectors/esp_lvgl_adapter/touch_read_0.6.4.c"

APPLY = r'''
include("${FIX}")
file(READ "${IN}" code)
muse_lvgl_adapter_touch_fix_text("${code}" 1 code)
file(WRITE "${OUT}" "${code}")
'''

DRIVER = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_INVALID_RESPONSE 0x108
#define ESP_ERR_NOT_FINISHED 0x10C
typedef int BaseType_t;
#define pdTRUE 1
#define pdFALSE 0
typedef struct { int v; } sem_t_;
typedef sem_t_ *SemaphoreHandle_t;
static BaseType_t xSemaphoreTake(SemaphoreHandle_t s, uint32_t t)
{
    (void)t;
    if (!s->v) return pdFALSE;
    s->v = 0;
    return pdTRUE;
}

typedef int32_t lv_coord_t;
typedef struct { lv_coord_t x, y; } lv_point_t;
typedef enum { LV_INDEV_STATE_RELEASED = 0, LV_INDEV_STATE_PRESSED = 1 } lv_indev_state_t;
typedef struct { lv_point_t point; lv_indev_state_t state; } lv_indev_data_t;
typedef struct lv_indev_t lv_indev_t;
typedef struct { uint16_t x, y; uint8_t track_id; } esp_lcd_touch_point_data_t;
#define MAX_TOUCH_POINTS_V9 5
typedef struct esp_lcd_touch_s *esp_lcd_touch_handle_t;

/* the panel's own state, and what the reads of it saw */
static int g_panel_down;      /* the controller reports a finger */
static esp_err_t g_read_ret;  /* next read return code */
static int g_read_data_calls; /* esp_lcd_touch_read_data() invocations */
static int g_get_data_calls;  /* esp_lcd_touch_get_data() invocations */
static int g_custom_calls;    /* custom_touch_read() invocations */

typedef struct {
    esp_lcd_touch_handle_t handle;
    struct { float x, y; } scale;
    struct {
        esp_err_t (*custom_touch_read)(esp_lcd_touch_handle_t, esp_lcd_touch_point_data_t *, uint8_t *, uint8_t,
                                       void *);
        void *user_ctx;
    } cbs;
    bool with_irq;
    SemaphoreHandle_t touch_sem;
    lv_point_t last_point;
    lv_indev_state_t last_state;        /*!< Last touch state */
} esp_lv_adapter_touch_ctx_t;

static esp_lv_adapter_touch_ctx_t g_ctx;
static void *lv_indev_get_driver_data(lv_indev_t *indev) { (void)indev; return &g_ctx; }

static esp_err_t esp_lcd_touch_read_data(esp_lcd_touch_handle_t h)
{
    (void)h;
    g_read_data_calls++;
    if (g_read_ret != ESP_OK) {
        /* Model drivers whose cached points read 0 after a failed read: if
         * get_data() ran after the error, it would synthesize a false lift. */
        g_panel_down = 0;
        return g_read_ret;
    }
    return ESP_OK;
}
static esp_err_t esp_lcd_touch_get_data(esp_lcd_touch_handle_t h, esp_lcd_touch_point_data_t *d, uint8_t *count,
                                        uint8_t max)
{
    (void)h, (void)max;
    g_get_data_calls++;
    *count = g_panel_down ? 1 : 0;
    if (g_panel_down) d[0] = (esp_lcd_touch_point_data_t){ .x = 100, .y = 200, .track_id = 0 };
    return ESP_OK;
}
static esp_err_t fake_custom_read(esp_lcd_touch_handle_t h, esp_lcd_touch_point_data_t *d, uint8_t *count,
                                  uint8_t max, void *ctx)
{
    (void)h, (void)max, (void)ctx;
    g_custom_calls++;
    if (g_read_ret != ESP_OK) {
        *count = 0;
        return g_read_ret;
    }
    *count = g_panel_down ? 1 : 0;
    if (g_panel_down) d[0] = (esp_lcd_touch_point_data_t){ .x = 50, .y = 60, .track_id = 0 };
    return ESP_OK;
}

VECTOR_HERE

static void reset_ctx(sem_t_ *sem, bool custom)
{
    sem->v = 0;
    memset(&g_ctx, 0, sizeof(g_ctx));
    g_ctx.handle = (esp_lcd_touch_handle_t)1;
    g_ctx.scale.x = 1.0f;
    g_ctx.scale.y = 1.0f;
    g_ctx.with_irq = true;
    g_ctx.touch_sem = sem;
    g_ctx.last_state = LV_INDEV_STATE_RELEASED;
    if (custom) g_ctx.cbs.custom_touch_read = fake_custom_read;
    g_read_ret = ESP_OK;
    g_panel_down = 0;
}

int main(void)
{
    sem_t_ sem = { 0 };
    lv_indev_data_t d;

    /* 1. At rest, no interrupt: the panel isn't read. */
    reset_ctx(&sem, false);
    int before = g_read_data_calls;
    lvgl_touch_read((lv_indev_t *)1, &d);
    printf("rest reads=%d state=%d\n", g_read_data_calls - before, (int)d.state);

    /* 2. Touch-down signalled by an interrupt. */
    g_panel_down = 1;
    sem.v = 1;
    lvgl_touch_read((lv_indev_t *)1, &d);
    printf("down state=%d x=%d y=%d\n", (int)d.state, (int)d.point.x, (int)d.point.y);

    /* 3. Lift with NO interrupt: 5 ticks. */
    g_panel_down = 0;
    int lifted = -1;
    int after_lift_reads = 0;
    for (int i = 0; i < 5; i++) {
        int r0 = g_read_data_calls;
        lvgl_touch_read((lv_indev_t *)1, &d);
        if (lifted >= 0) after_lift_reads += g_read_data_calls - r0;
        if (d.state == LV_INDEV_STATE_RELEASED && lifted < 0) lifted = i;
    }
    printf("lift seen at=%d after_lift_reads=%d\n", lifted, after_lift_reads);

    /* 4. Isolated ESP_ERR_NOT_FINISHED on forced read: keep PRESSED, skip get_data, DO NOT pause;
     * an ESP_OK read resets the streak, and the next tick catches a no-INT lift. */
    reset_ctx(&sem, false);
    g_panel_down = 1;
    sem.v = 1;
    lvgl_touch_read((lv_indev_t *)1, &d);
    g_read_ret = ESP_ERR_NOT_FINISHED;
    int get0 = g_get_data_calls;
    lvgl_touch_read((lv_indev_t *)1, &d);
    lvgl_touch_read((lv_indev_t *)1, &d);
    int nf_state = (int)d.state;
    int nf_get_calls = g_get_data_calls - get0;
    /* ESP_OK while still down resets the consecutive NOT_FINISHED counter. */
    g_read_ret = ESP_OK;
    g_panel_down = 1;
    lvgl_touch_read((lv_indev_t *)1, &d);
    g_read_ret = ESP_ERR_NOT_FINISHED;
    lvgl_touch_read((lv_indev_t *)1, &d);
    g_read_ret = ESP_OK;
    g_panel_down = 0;
    int r0 = g_read_data_calls;
    lvgl_touch_read((lv_indev_t *)1, &d);
    printf("not_finished_once state=%d get_calls=%d next_reads=%d lift_state=%d\n",
           nf_state, nf_get_calls, g_read_data_calls - r0, (int)d.state);

    /* 5. Three consecutive ESP_ERR_NOT_FINISHED on forced reads: pause on the 3rd until
     * the next interrupt-signalled read clears the flag and resets the counter. */
    reset_ctx(&sem, false);
    g_panel_down = 1;
    sem.v = 1;
    lvgl_touch_read((lv_indev_t *)1, &d);
    g_read_ret = ESP_ERR_NOT_FINISHED;
    get0 = g_get_data_calls;
    r0 = g_read_data_calls;
    for (int i = 0; i < 6; i++) lvgl_touch_read((lv_indev_t *)1, &d);
    int nf3_state = (int)d.state;
    int nf3_reads = g_read_data_calls - r0;
    int nf3_get_calls = g_get_data_calls - get0;
    g_read_ret = ESP_OK;
    g_panel_down = 1;
    sem.v = 1;
    lvgl_touch_read((lv_indev_t *)1, &d);
    g_panel_down = 0;
    lvgl_touch_read((lv_indev_t *)1, &d);
    printf("not_finished_3x state=%d reads=%d get_calls=%d rearmed_lift=%d\n",
           nf3_state, nf3_reads, nf3_get_calls, (int)d.state);

    /* 6. ESP_ERR_INVALID_RESPONSE on forced read: pause immediately until next interrupt-signalled read. */
    reset_ctx(&sem, false);
    g_panel_down = 1;
    sem.v = 1;
    lvgl_touch_read((lv_indev_t *)1, &d);
    g_read_ret = ESP_ERR_INVALID_RESPONSE;
    get0 = g_get_data_calls;
    lvgl_touch_read((lv_indev_t *)1, &d);
    int ir_state = (int)d.state;
    int ir_get_calls = g_get_data_calls - get0;
    int ir_paused_reads = 0;
    for (int i = 0; i < 5; i++) {
        int rr = g_read_data_calls;
        lvgl_touch_read((lv_indev_t *)1, &d);
        ir_paused_reads += g_read_data_calls - rr;
    }
    g_read_ret = ESP_OK;
    g_panel_down = 1;
    sem.v = 1;
    lvgl_touch_read((lv_indev_t *)1, &d);
    int after_irq = (int)d.state;
    g_panel_down = 0;
    lvgl_touch_read((lv_indev_t *)1, &d);
    printf("invalid_resp state=%d get_calls=%d paused_reads=%d after_irq=%d rearmed_lift=%d\n",
           ir_state, ir_get_calls, ir_paused_reads, after_irq, (int)d.state);

    /* 7. ESP_FAIL on forced read: same immediate pause. */
    reset_ctx(&sem, false);
    g_panel_down = 1;
    sem.v = 1;
    lvgl_touch_read((lv_indev_t *)1, &d);
    g_read_ret = ESP_FAIL;
    get0 = g_get_data_calls;
    lvgl_touch_read((lv_indev_t *)1, &d);
    int ef_state = (int)d.state;
    int ef_get_calls = g_get_data_calls - get0;
    int ef_paused_reads = 0;
    for (int i = 0; i < 3; i++) {
        int rr = g_read_data_calls;
        lvgl_touch_read((lv_indev_t *)1, &d);
        ef_paused_reads += g_read_data_calls - rr;
    }
    printf("esp_fail state=%d get_calls=%d paused_reads=%d\n", ef_state, ef_get_calls, ef_paused_reads);

    /* 8. custom_touch_read: NOT_FINISHED once keeps polling; 3x pauses; INVALID_RESPONSE and ESP_FAIL pause. */
    reset_ctx(&sem, true);
    g_panel_down = 1;
    sem.v = 1;
    lvgl_touch_read((lv_indev_t *)1, &d);
    g_read_ret = ESP_ERR_NOT_FINISHED;
    lvgl_touch_read((lv_indev_t *)1, &d);
    int c_nf_state = (int)d.state;
    g_read_ret = ESP_OK;
    g_panel_down = 0;
    lvgl_touch_read((lv_indev_t *)1, &d);
    int c_nf_lift = (int)d.state;
    /* 3 consecutive NOT_FINISHED pause custom_touch_read. */
    g_panel_down = 1;
    sem.v = 1;
    lvgl_touch_read((lv_indev_t *)1, &d);
    g_read_ret = ESP_ERR_NOT_FINISHED;
    int c0 = g_custom_calls;
    for (int i = 0; i < 5; i++) lvgl_touch_read((lv_indev_t *)1, &d);
    int c_nf3_calls = g_custom_calls - c0;
    /* Re-arm via interrupt, then INVALID_RESPONSE pauses immediately. */
    g_read_ret = ESP_OK;
    g_panel_down = 1;
    sem.v = 1;
    lvgl_touch_read((lv_indev_t *)1, &d);
    g_read_ret = ESP_ERR_INVALID_RESPONSE;
    lvgl_touch_read((lv_indev_t *)1, &d);
    int c_ir_state = (int)d.state;
    c0 = g_custom_calls;
    for (int i = 0; i < 3; i++) lvgl_touch_read((lv_indev_t *)1, &d);
    int c_ir_paused = g_custom_calls - c0;
    /* Re-arm via interrupt, then ESP_FAIL pauses immediately. */
    g_read_ret = ESP_OK;
    g_panel_down = 1;
    sem.v = 1;
    lvgl_touch_read((lv_indev_t *)1, &d);
    g_read_ret = ESP_FAIL;
    lvgl_touch_read((lv_indev_t *)1, &d);
    int c_ef_state = (int)d.state;
    c0 = g_custom_calls;
    for (int i = 0; i < 4; i++) lvgl_touch_read((lv_indev_t *)1, &d);
    int c_ef_paused = g_custom_calls - c0;
    g_read_ret = ESP_OK;
    g_panel_down = 0;
    sem.v = 1;
    lvgl_touch_read((lv_indev_t *)1, &d);
    printf("custom nf_state=%d nf_lift=%d nf3_calls=%d ir_state=%d ir_paused=%d ef_state=%d ef_paused=%d irq_lift=%d\n",
           c_nf_state, c_nf_lift, c_nf3_calls, c_ir_state, c_ir_paused, c_ef_state, c_ef_paused, (int)d.state);

    /* 9. custom_touch_read returning ESP_ERR_INVALID_STATE with count == 0
     *    (lost press waiting for a 0-point lift): releases LVGL now while
     *    keeping forced reads running until ESP_OK with count == 0 stops them. */
    reset_ctx(&sem, true);
    g_panel_down = 1;
    sem.v = 1;
    lvgl_touch_read((lv_indev_t *)1, &d);
    g_read_ret = ESP_ERR_INVALID_STATE;
    lvgl_touch_read((lv_indev_t *)1, &d);
    int g_state = (int)d.state;
    c0 = g_custom_calls;
    lvgl_touch_read((lv_indev_t *)1, &d);   /* forced read while gone (no IRQ) */
    int g_forced = g_custom_calls - c0;
    g_read_ret = ESP_OK;
    g_panel_down = 0;
    lvgl_touch_read((lv_indev_t *)1, &d);   /* working 0-point lift clears gone */
    c0 = g_custom_calls;
    lvgl_touch_read((lv_indev_t *)1, &d);   /* back at rest: no further forced reads */
    int g_rest = g_custom_calls - c0;
    printf("gone state=%d forced=%d rest=%d\n", g_state, g_forced, g_rest);
    return 0;
}
'''


def cmake() -> str:
    for name in ("cmake3", "cmake"):
        if shutil.which(name):
            return name
    raise AssertionError("cmake not on PATH")


class TouchReadFix(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cc = os.environ.get("CC", "cc").split()
        if shutil.which(cc[0]) is None:
            raise unittest.SkipTest("C compiler not available")
        cls.cmake = cmake()
        cls.tmp = tempfile.TemporaryDirectory()
        t = Path(cls.tmp.name)
        cls.script = t / "apply.cmake"
        cls.script.write_text(APPLY)
        raw_c = DRIVER.replace("VECTOR_HERE", VECTOR.read_text())
        cls.before_c = t / "before.c"
        cls.before_c.write_text(raw_c)
        cls.after_c = t / "after.c"
        subprocess.run([cls.cmake, f"-DFIX={FIX}", f"-DIN={cls.before_c}", f"-DOUT={cls.after_c}", "-P",
                        str(cls.script)], check=True, capture_output=True, text=True)
        cls.out = {}
        for name, c in (("before", cls.before_c), ("after", cls.after_c)):
            exe = t / name
            r = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                                *sanitizer_flags("-fno-sanitize-recover=all"), str(c), "-o", str(exe)],
                               capture_output=True, text=True)
            if r.returncode:
                raise AssertionError(r.stdout + r.stderr)
            cls.out[name] = subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout

    @classmethod
    def tearDownClass(cls) -> None:
        cls.tmp.cleanup()

    def test_a_lift_with_no_interrupt_is_seen_at_the_next_read(self) -> None:
        self.assertIn("lift seen at=-1", self.out["before"])   # upstream: never, until the next touch's interrupt
        # fixed: the next read reads the panel, sees the lift, and stops polling once released
        self.assertIn("lift seen at=0 after_lift_reads=0", self.out["after"])

    def test_a_finger_down_is_still_taken_and_rest_still_waits_for_its_interrupt(self) -> None:
        for name in ("before", "after"):
            with self.subTest(code=name):
                self.assertIn("rest reads=0 state=0", self.out[name])   # at rest: no read without an interrupt
                self.assertIn("down state=1 x=100 y=200", self.out[name])

    def test_a_failed_forced_read_keeps_state_and_pauses_until_next_interrupt(self) -> None:
        after = self.out["after"]
        # Isolated ESP_ERR_NOT_FINISHED: keeps PRESSED, skips get_data, keeps polling -> catches no-INT lift.
        self.assertIn("not_finished_once state=1 get_calls=0 next_reads=1 lift_state=0", after)
        # 3 consecutive ESP_ERR_NOT_FINISHED: pauses on the 3rd (3 reads out of 6 ticks), re-arms on next interrupt.
        self.assertIn("not_finished_3x state=1 reads=3 get_calls=0 rearmed_lift=0", after)
        # ESP_ERR_INVALID_RESPONSE: pauses immediately until next interrupt-signalled read.
        self.assertIn("invalid_resp state=1 get_calls=0 paused_reads=0 after_irq=1 rearmed_lift=0", after)
        # ESP_FAIL: pauses immediately.
        self.assertIn("esp_fail state=1 get_calls=0 paused_reads=0", after)
        # custom_touch_read: isolated NOT_FINISHED polls, 3x pauses, INVALID_RESPONSE & ESP_FAIL pause immediately.
        self.assertIn("custom nf_state=1 nf_lift=0 nf3_calls=3 ir_state=1 ir_paused=0 ef_state=1 ef_paused=0 irq_lift=0",
                      after)
        # custom_touch_read returning ESP_ERR_INVALID_STATE with count == 0 releases LVGL while keeping forced reads
        # until a working 0-point report (ESP_OK) returns to interrupt-gated rest.
        self.assertIn("gone state=0 forced=1 rest=0", after)

    def test_the_edit_refuses_text_it_was_not_made_for(self) -> None:
        # applied twice (or to a fixed upstream) it stops the build instead of guessing
        t = Path(self.tmp.name)
        r = subprocess.run([self.cmake, f"-DFIX={FIX}", f"-DIN={self.after_c}", f"-DOUT={t / 'twice.c'}", "-P",
                            str(self.script)], capture_output=True, text=True)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("re-check its interrupt-mode read", " ".join(r.stderr.split()))

    def test_product_style_build_compiles_the_patched_adapter_files(self) -> None:
        # An enclosing product project (docs/product-integration.md) includes
        # esp32/cmake/project.cmake and calls project() without esp32/CMakeLists.txt.
        # Verify it still runs cmake/esp_lvgl_adapter_fix.cmake through the muse
        # component and emits the patched build-dir sources in compile_commands.json.
        self.assertNotIn("esp_lvgl_adapter_fix.cmake", (ROOT / "CMakeLists.txt").read_text())
        pause_vec = (ROOT / "tests/vectors/esp_lvgl_adapter/pause_0.6.4.c").read_text()
        touch_vec = VECTOR.read_text()
        with tempfile.TemporaryDirectory() as d:
            tmp = Path(d)
            idf = tmp / "fake_idf"
            (idf / "tools/cmake").mkdir(parents=True)
            adapter_dir = tmp / "espressif__esp_lvgl_adapter"
            (adapter_dir / "src/adapter").mkdir(parents=True)
            (adapter_dir / "src/input").mkdir(parents=True)
            (adapter_dir / "idf_component.yml").write_text('version: "0.6.4"\n')
            (adapter_dir / "src/adapter/esp_lv_adapter.c").write_text(pause_vec)
            # Real 0.6.4 has two copies of esp_lv_adapter_touch_ctx_t and lvgl_touch_read (LVGL v9 and v8).
            ctx_struct = (
                "typedef struct {\n"
                "    lv_indev_state_t last_state;        /*!< Last touch state */\n"
                "} esp_lv_adapter_touch_ctx_t;\n"
            )
            (adapter_dir / "src/input/esp_lv_adapter_input_touch.c").write_text(
                "#if 1\n" + ctx_struct + touch_vec + "\n#else\n" + ctx_struct + touch_vec + "\n#endif\n"
            )
            lvgl_dir = tmp / "lvgl__lvgl"
            lvgl_dir.mkdir()
            (lvgl_dir / "stub.c").write_text("void lvgl_stub(void) {}\n")
            (idf / "tools/cmake/project.cmake").write_text(f"""
cmake_policy(SET CMP0057 NEW)
set(_IDF_BUILD_COMPONENTS espressif__esp_lvgl_adapter)
function(idf_build_set_property property value)
    set(_IDF_PROP_${{property}} "${{value}}" CACHE INTERNAL "")
endfunction()
function(idf_build_get_property out property)
    if(property STREQUAL "BUILD_COMPONENTS")
        set(${{out}} "${{_IDF_BUILD_COMPONENTS}}" PARENT_SCOPE)
    elseif(property STREQUAL "IDF_TARGET")
        set(${{out}} "esp32s3" PARENT_SCOPE)
    else()
        set(${{out}} "${{_IDF_PROP_${{property}}}}" PARENT_SCOPE)
    endif()
endfunction()
function(idf_component_get_property out component property)
    if(component STREQUAL "espressif__esp_lvgl_adapter" AND property STREQUAL "COMPONENT_LIB")
        set(${{out}} __idf_espressif__esp_lvgl_adapter PARENT_SCOPE)
    elseif(component STREQUAL "espressif__esp_lvgl_adapter" AND property STREQUAL "COMPONENT_DIR")
        set(${{out}} "{adapter_dir}" PARENT_SCOPE)
    elseif(component STREQUAL "lvgl__lvgl" AND property STREQUAL "COMPONENT_LIB")
        set(${{out}} __idf_lvgl__lvgl PARENT_SCOPE)
    elseif(component STREQUAL "lvgl__lvgl" AND property STREQUAL "COMPONENT_DIR")
        set(${{out}} "{lvgl_dir}" PARENT_SCOPE)
    else()
        set(${{out}} "" PARENT_SCOPE)
    endif()
endfunction()
macro(idf_component_register)
endmacro()
macro(project name)
    _project(${{name}} C)
    if(NOT "{ROOT}/components" IN_LIST EXTRA_COMPONENT_DIRS)
        message(FATAL_ERROR "project.cmake did not add esp32/components to EXTRA_COMPONENT_DIRS")
    endif()
    add_library(__idf_lvgl__lvgl STATIC "{lvgl_dir}/stub.c")
    add_library(__idf_espressif__esp_lvgl_adapter STATIC
        "{adapter_dir}/src/adapter/esp_lv_adapter.c"
        "{adapter_dir}/src/input/esp_lv_adapter_input_touch.c")
    set(CONFIG_MUSE_ENABLED ON)
    set(COMPONENT_DIR "{ROOT}/components/muse")
    set(COMPONENT_LIB __idf_muse)
    add_library(__idf_muse INTERFACE)
    include("${{COMPONENT_DIR}}/CMakeLists.txt")
endmacro()
""")
            prod = tmp / "product"
            prod.mkdir()
            (prod / "CMakeLists.txt").write_text(f"""
cmake_minimum_required(VERSION 3.16)
include("{ROOT}/cmake/project.cmake")
project(product_app)
""")
            build = tmp / "build"
            env = dict(os.environ, IDF_PATH=str(idf))
            r = subprocess.run([self.cmake, "-S", str(prod), "-B", str(build), "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON"],
                               env=env, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("esp_lvgl_adapter 0.6.4: pause handshake and touch read fixed", r.stdout)
            cmds = json.loads((build / "compile_commands.json").read_text())
            files = {Path(entry["file"]).resolve() for entry in cmds}
            patched_touch = (build / "esp_lvgl_adapter_fix/esp_lv_adapter_input_touch.c").resolve()
            patched_pause = (build / "esp_lvgl_adapter_fix/esp_lv_adapter.c").resolve()
            self.assertIn(patched_touch, files)
            self.assertIn(patched_pause, files)
            self.assertNotIn((adapter_dir / "src/input/esp_lv_adapter_input_touch.c").resolve(), files)
            self.assertNotIn((adapter_dir / "src/adapter/esp_lv_adapter.c").resolve(), files)
            self.assertIn("forced_read_gone", patched_touch.read_text())


if __name__ == "__main__":
    unittest.main()
