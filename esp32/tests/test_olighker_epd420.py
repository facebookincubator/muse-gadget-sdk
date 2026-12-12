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
import os
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


BOARD = Path(__file__).resolve().parents[1] / "main" / "boards" / "olighker-esp32-aio-01-epd420-4c-muse"


# The status task (restore_task) and led_status_set_state with the panel and Link faked.
PROMPT_HARNESS = r"""
#include <assert.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include "led_status.h"
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL (-1)
typedef unsigned TickType_t;
#define pdTRUE 1
#define pdPASS 1
#define portMAX_DELAY 0xffffffffu
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define ESP_LOGI(tag, ...) ((void)(tag))
typedef int *SemaphoreHandle_t;
typedef int *TaskHandle_t;
static int the_lock, locks;
static SemaphoreHandle_t s_lock;
static TaskHandle_t s_restore_task;
static const char *TAG = "epd420";
static SemaphoreHandle_t xSemaphoreCreateMutex(void) { return &the_lock; }
static void vSemaphoreDelete(SemaphoreHandle_t m) { (void)m; }
static int xSemaphoreTake(SemaphoreHandle_t m, TickType_t t) { (void)m; (void)t; locks++; return pdTRUE; }
static void xSemaphoreGive(SemaphoreHandle_t m) { (void)m; locks--; }
static int xTaskCreate(void (*fn)(void *), const char *name, int stack, void *arg, int prio, TaskHandle_t *task) {
    (void)fn; (void)name; (void)stack; (void)arg; (void)prio;
    *task = &the_lock;
    return pdPASS;
}
static void xTaskNotifyGive(TaskHandle_t t) { (void)t; }
static void vTaskDelay(TickType_t t) { (void)t; }
static esp_err_t bus = ESP_OK;
static esp_err_t jd79668_init_bus(void) { return bus; }
typedef enum {
    CARD_NONE, CARD_STARTING, CARD_PAIR, CARD_CONFIRM, CARD_CONNECTING,
    CARD_CONNECTED, CARD_RECONNECTING, CARD_ERROR,
} status_card_t;
static atomic_int s_card;
static atomic_bool s_ready, s_paired, s_restore_pending, s_picture_visible, s_force_restore;
static bool s_staging;
/* Link (link_pairing.c): a prompt takes a press once it is presented; a late display presents it itself, and a hiding
 * undoes that (a report whose epoch a hiding has passed is stale). */
static bool armed, late, presented;
static uint32_t hide_epoch;
static bool link_pairing_confirmation_armed(void) { return armed; }
static void link_pairing_set_late_prompt(void) { late = true; }
static uint32_t link_pairing_prompt_epoch(void) { return hide_epoch; }
static void link_pairing_prompt_presented_at(uint32_t epoch) { if (epoch == hide_epoch && armed) presented = true; }
static void link_pairing_prompt_hidden(void) { hide_epoch++; if (late) presented = false; }
static void prompt(void) { armed = true; presented = !late; }
static bool press(void) {
    bool ok = armed && presented;
    if (ok) armed = presented = false;
    return ok;
}
/* The panel: the card a refresh drew, whether refreshes fail, and another task's step run while one refreshes. */
static status_card_t drawn;
static bool draw_fails;
static void (*during_refresh)(void);
static bool draw_status_card(status_card_t card, void (*starts)(void)) {
    starts();   /* its pixels are written: the refresh starts (and may fail) */
    void (*r)(void) = during_refresh;
    during_refresh = NULL;
    if (r) r();
    if (draw_fails) return false;
    drawn = card;
    return true;
}
/* The task's waits: each runs the next step (notified, or a timeout). */
typedef struct { void (*run)(void); bool notified; } step_t;
static const step_t *steps;
static int step, nsteps;
static jmp_buf done;
static uint32_t ulTaskNotifyTake(int clear, TickType_t ticks) {
    (void)clear; (void)ticks;
    if (step == nsteps) longjmp(done, 1);
    const step_t *s = &steps[step++];
    s->run();
    return s->notified;
}
@TASK@
/* A picture's bands (led_status_draw_rect) and the panel's refresh of it. */
enum { EPD420_HEIGHT = 300 };
static int s_written, s_band_rows;
static bool s_panel_started;
static bool flush_band(void) { return true; }
static bool write_white_to(int end) { (void)end; return true; }
static esp_err_t jd79668_end_frame(bool refresh) {
    void (*r)(void) = during_refresh;
    during_refresh = NULL;
    if (refresh && r) r();
    return ESP_OK;
}
@IMAGE@
static void first(void) {}
/* The prompt's card is on the panel: one press confirms; Link moves on, and a new prompt (another phone) arrives while
 * the next card's refresh takes the panel. */
static void new_prompt_mid_refresh(void) {
    prompt();
    led_status_set_state(LED_STATE_PAIRING_CONFIRM_REQUIRED);
}
static void confirmed(void) {
    assert(drawn == CARD_CONFIRM && press());
    during_refresh = new_prompt_mid_refresh;
    led_status_set_state(LED_STATE_AUTH_OK);
}
/* The new prompt's card isn't on the panel yet: no press counts. */
static void replaced(void) { assert(drawn == CARD_CONNECTING && armed && !press()); }
/* Its own card's refresh presents it: one press confirms. */
static void drawn_again(void) { assert(drawn == CARD_CONFIRM && press()); }
/* Another phone's prompt over the card on the panel, then the agent's name arrives: the card's redraw takes the prompt
 * off the panel as it starts, so a press while it refreshes confirms nothing, and one press confirms once that refresh
 * is done; a redraw that fails leaves it off show until a retry's refresh is done. */
static void not_while_redrawn(void) { assert(armed && !press()); }
static void name_arrives(void) {
    prompt();
    led_status_set_state(LED_STATE_PAIRING_CONFIRM_REQUIRED);
    assert(presented);
    during_refresh = not_while_redrawn;
    atomic_store(&s_restore_pending, true);   /* as led_status_set_title() asks for the redraw */
}
static void name_drawn(void) {
    assert(drawn == CARD_CONFIRM && !during_refresh && press());
    prompt();
    led_status_set_state(LED_STATE_PAIRING_CONFIRM_REQUIRED);
    draw_fails = true;
    during_refresh = not_while_redrawn;
    atomic_store(&s_restore_pending, true);
}
static void name_failed(void) {
    assert(!during_refresh && armed && !presented && !press());
    draw_fails = false;
}
static void name_retried(void) { assert(drawn == CARD_CONFIRM && press()); }
/* A picture comes while the prompt's card is on the panel: while its bands are written the card is still there and a
 * press counts; its refresh takes the prompt off show as it starts, and the card is drawn back over the picture. */
static void picture_over_prompt(void) {
    prompt();
    led_status_set_state(LED_STATE_PAIRING_CONFIRM_REQUIRED);
    assert(presented);
    assert(epd420_begin_image());
    s_panel_started = true;   /* its first band went to the panel's RAM */
    assert(presented);        /* written, not shown: the card is on the panel */
    during_refresh = not_while_redrawn;
    assert(epd420_finish_image(true));
    assert(!during_refresh && armed && !presented && atomic_load(&s_restore_pending));
}
static void card_back(void) { assert(drawn == CARD_CONFIRM && press()); }
int main(void) {
    /* An init that fails still leaves the prompt late: no press confirms an unshown prompt. */
    bus = ESP_FAIL;
    assert(!led_status_init());
    prompt();
    assert(late && !press());
    armed = false;
    bus = ESP_OK;
    assert(led_status_init());
    static const step_t script[] = {{first, true}, {confirmed, true}, {replaced, true}, {drawn_again, false},
                                    {name_arrives, true}, {name_drawn, true}, {name_failed, false},
                                    {name_retried, false}, {picture_over_prompt, true}, {card_back, false}};
    steps = script;
    nsteps = (int)(sizeof(script) / sizeof(script[0]));
    prompt();
    led_status_set_state(LED_STATE_PAIRING_CONFIRM_REQUIRED);
    if (!setjmp(done)) restore_task(NULL);
    assert(step == nsteps && !locks);
    return 0;
}
"""


class Epd420Tests(unittest.TestCase):
    def test_four_ink_palette(self):
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or not shutil.which(cc[0]):
            self.skipTest("C compiler unavailable")
        with tempfile.TemporaryDirectory() as directory:
            scratch = Path(directory)
            source = scratch / "test.c"
            exe = scratch / "test.exe"
            source.write_text(r'''
#include <assert.h>
#include "ink.h"

static uint16_t rgb565(unsigned r, unsigned g, unsigned b) {
    return (r >> 3) << 11 | (g >> 2) << 5 | (b >> 3);
}

static unsigned gray_white_count(unsigned gray) {
    unsigned white = 0;
    for (unsigned y = 0; y < 16; ++y) {
        for (unsigned x = 0; x < 16; ++x) {
            unsigned ink = epd420_ink(rgb565(gray, gray, gray), x, y);
            assert(ink == INK_BLACK || ink == INK_WHITE);
            white += ink == INK_WHITE;
        }
    }
    return white;
}

int main(void) {
    for (unsigned y = 0; y < 16; ++y) {
        for (unsigned x = 0; x < 16; ++x) {
            assert(epd420_ink(0, x, y) == INK_BLACK);
            assert(epd420_ink(0xffff, x, y) == INK_WHITE);
            assert(epd420_ink(0xffe0, x, y) == INK_YELLOW);
            assert(epd420_ink(0xf800, x, y) == INK_RED);
            assert(epd420_ink(rgb565(122, 44, 51), x, y) == INK_RED);
        }
    }
    uint8_t band = 0;
    epd420_set_ink(&band, 0, INK_BLACK);
    epd420_set_ink(&band, 1, INK_WHITE);
    epd420_set_ink(&band, 2, INK_YELLOW);
    epd420_set_ink(&band, 3, INK_RED);
    assert(band == 0x1b);
    assert(gray_white_count(32) > 0);
    assert(gray_white_count(64) < gray_white_count(128));
    assert(gray_white_count(128) < gray_white_count(192));
    assert(gray_white_count(192) < 256);
    unsigned pink_red = 0, skin_black = 0;
    for (unsigned y = 0; y < 16; ++y) {
        for (unsigned x = 0; x < 16; ++x) {
            pink_red += epd420_ink(rgb565(240, 176, 192), x, y) == INK_RED;
            skin_black += epd420_ink(rgb565(224, 173, 140), x, y) == INK_BLACK;
        }
    }
    assert(pink_red < 64);
    assert(skin_black < 90);
    return 0;
}
''', encoding="utf-8")
            subprocess.run([*cc, "-std=c11", "-D_GNU_SOURCE", "-I", str(BOARD),
                            str(source), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

    def test_a_prompt_takes_a_press_only_once_its_own_card_is_on_the_panel(self):
        # A prompt that arrives while another card's refresh replaces the last prompt's card isn't presented until its
        # own card's refresh is done, nor while its card is redrawn with a new name; an init that fails leaves no
        # prompt confirmable unshown.
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or not shutil.which(cc[0]):
            self.skipTest("C compiler unavailable")
        source = (BOARD / "status.c").read_text(encoding="utf-8")
        task = source[source.index("// Link's setup prompt waits for its press"):
                      source.index("void led_status_set_title(")]
        with tempfile.TemporaryDirectory() as directory:
            scratch = Path(directory)
            harness = scratch / "prompt.c"
            exe = scratch / "prompt.exe"
            image = (source[source.index("bool epd420_begin_image(void)"):source.index("bool led_status_draw_rect(")]
                     + source[source.index("bool epd420_finish_image("):source.index("void led_status_draw_done(")])
            harness.write_text(PROMPT_HARNESS.replace("@TASK@", task).replace("@IMAGE@", image), encoding="utf-8")
            compiled = subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                                       "-I", str(BOARD.parents[1]), str(harness), "-o", str(exe)],
                                      capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
