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
import os
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


EPD_TASK_HARNESS = r"""
#include <assert.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "led_status.h"
#define CONFIG_HOMEHUB_BUTTON_LABEL "BOOT"
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL (-1)
typedef unsigned TickType_t;
#define pdTRUE 1
#define portMAX_DELAY 0xffffffffu
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
typedef int *SemaphoreHandle_t;
static int locks, panel_held, lock_held, mutex_held;
static SemaphoreHandle_t s_panel_lock = &panel_held, s_lock = &lock_held, s_mutex = &mutex_held;
/* Another task's step, run as the next lock is let go (racing), or, once the display has asked whether the prompt
 * is armed, at the first lock taken or let go with s_lock and s_mutex both free (racing_free: where another task could
 * take them). */
static void (*racing)(void), (*racing_free)(void);
static bool race_at_next_give, race_when_free;
static void race_if_free(void) {
    if (race_when_free && racing_free && !lock_held && !mutex_held) {
        void (*r)(void) = racing_free;
        racing_free = NULL;
        race_when_free = false;
        r();
    }
}
static void xSemaphoreTake(SemaphoreHandle_t m, TickType_t t) {
    (void)t;
    race_if_free();
    (*m)++;
    locks++;
}
static void xSemaphoreGive(SemaphoreHandle_t m) {
    (*m)--;
    locks--;
    if (race_at_next_give && racing) {
        void (*r)(void) = racing;
        racing = NULL;
        race_at_next_give = false;
        r();
    }
    race_if_free();
}
typedef void *TaskHandle_t;
static TaskHandle_t s_task;
static int notifies;
static void xTaskNotifyGive(TaskHandle_t t) { (void)t; notifies++; }
typedef int stack_monitor_t;
#define STACK_MONITOR_INIT 0
static void stack_monitor_poll(stack_monitor_t *s) { (void)s; }
#define STATUS_SETTLE_MS 1500
#define FULL_REFRESH_EVERY 10
#define EPD_FRAME_BYTES 8
static uint8_t frame[EPD_FRAME_BYTES], shown[EPD_FRAME_BYTES], canvas[EPD_FRAME_BYTES];
static uint8_t *s_frame = frame, *s_shown = shown, *s_canvas = canvas;
static size_t s_canvas_bytes = sizeof(canvas);
/* The panel: each refresh, whether it fails, and another task's step run while it is under way. */
static int refreshes;
static bool refresh_fails;
static void (*during_refresh)(void);
static esp_err_t update(const uint8_t *f, const uint8_t *prev, bool full);
static struct { int title_y, title_max_scale, status_y, status_scale;
                esp_err_t (*update)(const uint8_t *, const uint8_t *, bool); bool slow;
                esp_err_t (*update_gray4_planes)(const uint8_t *, const uint8_t *);
                esp_err_t (*update_gray16)(const uint8_t *);
                esp_err_t (*update_gray4)(const uint8_t *); } panel = {0, 1, 10, 1, update, false, NULL, NULL, NULL},
    *s_panel = &panel;
static esp_err_t update(const uint8_t *f, const uint8_t *prev, bool full) {
    (void)f; (void)prev; (void)full;
    refreshes++;
    if (during_refresh) {
        void (*d)(void) = during_refresh;
        during_refresh = NULL;
        d();
    }
    return refresh_fails ? ESP_FAIL : ESP_OK;
}
/* An image's refresh (draw_done): a black-and-white one, through the same update. */
#define ESP_ERR_INVALID_STATE 0x103
static uint8_t s_gray4_old[EPD_FRAME_BYTES], s_gray4_frame[EPD_FRAME_BYTES];
static int16_t s_err[8];
static void dither_gray4_planes(const uint8_t *c, uint8_t *o, uint8_t *f, int w, int h, int16_t *e) {
    (void)c; (void)o; (void)f; (void)w; (void)h; (void)e;
}
static void dither_gray4(const uint8_t *c, uint8_t *f, int w, int h, int16_t *e) {
    (void)c; (void)f; (void)w; (void)h; (void)e;
}
static void draw_character(void) {}
static void draw_text(const char *t, int y, int scale) { (void)t; (void)y; (void)scale; }
static void epd_dither(void) {}
static int s_fast_refreshes = FULL_REFRESH_EVERY;
static bool s_image_mode, s_image_dirty, s_status_drawn, s_refreshing, s_bench, s_drawn_bench;
static const char *s_drawn_label;
static char s_drawn_title[48], s_title[48];
static led_state_t s_state = LED_STATE_BOOT;
/* Link (link_pairing.c): the prompt armed, and the armings reported on the panel (a report again is nothing new; a
 * hiding undoes it, and a report whose epoch a hiding has passed is stale). A race armed (racing) runs as soon as the
 * display has read the epoch, before its report. */
static bool armed, reported;
static int presented;
static uint32_t hide_epoch;
static bool link_pairing_confirmation_armed(void) {
    race_when_free = racing_free != NULL;
    return armed;
}
static uint32_t link_pairing_prompt_epoch(void) { race_at_next_give = racing != NULL; return hide_epoch; }
static void link_pairing_prompt_presented_at(uint32_t epoch) {
    if (epoch != hide_epoch) return;
    presented += armed && !reported;
    reported = armed;
}
static void link_pairing_prompt_hidden(void) { hide_epoch++; reported = false; }
static bool s_ready = true;
#define EPD_W 4
#define EPD_H 2
#define EPD_COLOR 0
static uint16_t rgb565_from_be(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint8_t luma565(uint16_t px) { return (uint8_t)px; }
@LABEL@
/* The task's waits: each top-level one runs the next step (notified, or a timeout); the settle waits find nothing. */
typedef struct { void (*run)(void); bool notified; } step_t;
static const step_t *steps;
static int step, nsteps;
static TickType_t waited;
static jmp_buf done;
static uint32_t ulTaskNotifyTake(int clear, TickType_t ticks) {
    (void)clear;
    if (ticks == STATUS_SETTLE_MS) return 0;
    waited = ticks;
    if (step == nsteps) longjmp(done, 1);
    const step_t *s = &steps[step++];
    s->run();
    return s->notified;
}
@TASK@
@IMAGE@
@SET_STATE@
static const char *confirm(void) { return status_label(LED_STATE_PAIRING_CONFIRM_REQUIRED); }
/* An image on the panel, then a phone's first setup asks for the press. */
static void ask_over_image(void) {
    s_image_mode = s_image_dirty = true;
    s_state = LED_STATE_PAIRING_CONFIRM_REQUIRED;
    armed = true;
    reported = false;
}
static void drawn_over_image(void) {
    assert(!s_image_mode && s_drawn_label == confirm() && presented == 1 && waited == portMAX_DELAY);
    s_state = LED_STATE_BLE_CONNECTED;   /* a status comes in while the prompt waits */
}
static void kept(void) {
    assert(s_drawn_label == confirm() && waited == 8000);   /* held: looked at again till the prompt is over */
    armed = false;                                          /* it's over (the press, or the phone gave up) */
}
static void over(void) { assert(s_drawn_label == status_label(LED_STATE_BLE_CONNECTED) && waited == portMAX_DELAY); }
/* A refresh of the prompt that fails: it isn't on the panel, so no press counts, and it's drawn again on a timer. */
static void ask_failing(void) {
    s_state = LED_STATE_PAIRING_CONFIRM_REQUIRED;
    armed = refresh_fails = true;
    reported = false;
}
static void failed(void) {
    assert(presented == 1 && !s_status_drawn && waited == 1000);
    refresh_fails = false;
}
static void retried(void) { assert(presented == 2 && s_drawn_label == confirm() && waited == portMAX_DELAY); }
/* An image lands just after the task found the prompt on the panel, before its report: the report is stale, so the
 * prompt isn't armed under the image; the task draws it back over the image, and that report arms it. */
static void image_now(void) {
    static const uint16_t px[2] = {0};
    assert(led_status_draw_rect(0, 0, 2, 1, px) && s_image_mode);
    led_status_draw_done();   /* its refresh: over the prompt's card */
}
static void ask_racing_an_image(void) {
    s_state = LED_STATE_PAIRING_CONFIRM_REQUIRED;
    armed = true;
    reported = false;
    s_status_drawn = false;
    racing = image_now;
}
static void raced(void) { assert(presented == 2 && !reported && s_image_mode && !racing); }
static void drawn_back(void) { assert(presented == 3 && !s_image_mode && s_drawn_label == confirm()); }
/* The prompt ends and the status moves on, and a new session's prompt is asked for just as the task has read that
 * status: it isn't reported on show over the card replacing the old prompt's, and is drawn and presented next. */
static void new_prompt(void) {
    armed = true;
    reported = false;
    led_status_set_state(LED_STATE_PAIRING_CONFIRM_REQUIRED);
}
static void over_then_asked_again(void) {
    armed = reported = false;
    s_state = LED_STATE_AUTH_OK;
    racing_free = new_prompt;
    notifies = 0;
}
static void not_over_the_old_card(void) {
    assert(!racing_free && s_drawn_label == status_label(LED_STATE_AUTH_OK));
    assert(!reported && presented == 3 && notifies > 0);
}
static void presented_on_its_card(void) { assert(presented == 4 && reported && s_drawn_label == confirm()); }
/* A slow panel (a refresh of tens of seconds): a setup connection draws nothing, so the prompt that follows starts its
 * refresh at once and takes a press once that is done, one refresh after it was asked for. */
static int refreshes_at_ask;
static void not_yet(void) { assert(!reported); }   /* a press while the prompt's refresh runs confirms nothing */
static void slow_advertising(void) {
    armed = reported = false;
    panel.slow = true;
    s_state = LED_STATE_BLE_ADVERTISING;
}
static void slow_connected(void) {
    assert(s_drawn_label == status_label(LED_STATE_BLE_ADVERTISING));
    refreshes_at_ask = refreshes;
    led_status_set_state(LED_STATE_BLE_CONNECTED);
}
static void slow_asked(void) {
    assert(refreshes == refreshes_at_ask && s_drawn_label == status_label(LED_STATE_BLE_ADVERTISING));
    armed = true;
    reported = false;
    during_refresh = not_yet;
    led_status_set_state(LED_STATE_PAIRING_CONFIRM_REQUIRED);
}
static void slow_presented(void) {
    assert(presented == 5 && reported && refreshes == refreshes_at_ask + 1 && !during_refresh);
}
/* The phone gives up and the panel goes back to advertising; the next setup's prompt comes during that refresh. A
 * press then confirms nothing, and none during the prompt's own refresh either, which starts once that one is done:
 * the prompt takes a press only once its own refresh is done. */
static void prompt_lands(void) {
    armed = true;
    reported = false;
    refreshes_at_ask = refreshes;
    led_status_set_state(LED_STATE_PAIRING_CONFIRM_REQUIRED);
}
static void slow_gave_up(void) {
    armed = reported = false;
    s_state = LED_STATE_BLE_ADVERTISING;
    during_refresh = prompt_lands;
}
static void behind(void) {
    assert(s_drawn_label == status_label(LED_STATE_BLE_ADVERTISING) && !reported && presented == 5 && !during_refresh);
    during_refresh = not_yet;
}
static void slow_behind_presented(void) {
    assert(presented == 6 && reported && s_drawn_label == confirm() && refreshes == refreshes_at_ask + 1);
    assert(!during_refresh);
}
/* The agent's name arrives while the prompt's card is on the panel: the card's redraw takes it off the panel as it
 * starts, so a press while it refreshes confirms nothing, and it takes a press again once that refresh is done; a
 * redraw that fails leaves it off show until a retry's refresh is done. */
static void title_arrives(void) {
    snprintf(s_title, sizeof(s_title), "Kitchen");
    refreshes_at_ask = refreshes;
    during_refresh = not_yet;
}
static void title_drawn(void) {
    assert(presented == 7 && reported && s_drawn_label == confirm() && refreshes == refreshes_at_ask + 1);
    assert(!during_refresh);
    snprintf(s_title, sizeof(s_title), "Hall");
    refresh_fails = true;
    during_refresh = not_yet;
}
static void title_failed(void) {
    assert(presented == 7 && !reported && !s_status_drawn && waited == 1000);
    refresh_fails = false;
}
static void title_retried(void) { assert(presented == 8 && reported && s_drawn_label == confirm()); }
/* An image comes while the prompt's card is on the panel: while it's staged the card is still there and a press counts;
 * its refresh takes the prompt off show as it starts, and the card is drawn back over the image after it. */
static void image_staged(void) {
    static const uint16_t px[2] = {0};
    assert(led_status_draw_rect(0, 0, 2, 1, px) && s_image_mode);
    assert(reported && presented == 8);   /* staged: still on show */
    refreshes_at_ask = refreshes;
    during_refresh = not_yet;
    led_status_draw_done();
    assert(!during_refresh && refreshes == refreshes_at_ask + 1 && !reported);
}
static void image_card_back(void) {
    assert(presented == 9 && reported && !s_image_mode && s_drawn_label == confirm());
    assert(refreshes == refreshes_at_ask + 2);
}
/* Another phone takes the prompt over while an image is only staged over its card: that card is still the one on the
 * panel, so the new prompt is on show at once (a press counts), and the card stays (the staged image goes). */
static void takeover_over_staged_image(void) {
    static const uint16_t px[2] = {0};
    assert(led_status_draw_rect(0, 0, 2, 1, px) && s_image_mode);
    refreshes_at_ask = refreshes;
    armed = true;
    reported = false;   /* the takeover's arming: on show only once reported */
    led_status_set_state(LED_STATE_PAIRING_CONFIRM_REQUIRED);
    assert(reported && presented == 10);
}
static void takeover_card_kept(void) {
    assert(reported && presented == 10 && !s_image_mode && s_drawn_label == confirm());
    assert(refreshes == refreshes_at_ask && waited == portMAX_DELAY);
}
int main(void) {
    static const step_t script[] = {
        {ask_over_image, true}, {drawn_over_image, true}, {kept, false}, {over, false},
        {ask_failing, true}, {failed, false}, {retried, false},
        {ask_racing_an_image, true}, {raced, true}, {drawn_back, false},
        {over_then_asked_again, true}, {not_over_the_old_card, true}, {presented_on_its_card, false},
        {slow_advertising, true}, {slow_connected, true}, {slow_asked, true}, {slow_presented, false},
        {slow_gave_up, true}, {behind, true}, {slow_behind_presented, false},
        {title_arrives, true}, {title_drawn, true}, {title_failed, false}, {title_retried, false},
        {image_staged, true}, {image_card_back, false},
        {takeover_over_staged_image, true}, {takeover_card_kept, false},
    };
    steps = script;
    nsteps = (int)(sizeof(script) / sizeof(script[0]));
    if (!setjmp(done)) epd_task(NULL);
    assert(step == nsteps && !locks);
    return 0;
}
"""


SPECTRA6_FAKES = {
    "esp_err.h": "#pragma once\ntypedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_FAIL (-1)\n#define ESP_ERR_NO_MEM 0x101\n"
                 "#define ESP_ERR_TIMEOUT 0x107\nstatic inline const char *esp_err_to_name(esp_err_t e) { (void)e; return \"err\"; }\n",
    "driver/gpio.h": "#pragma once\n#include <stdint.h>\n#include \"esp_err.h\"\n"
                     "typedef struct { uint64_t pin_bit_mask; int mode; int pull_up_en; } gpio_config_t;\n"
                     "#define GPIO_MODE_OUTPUT 2\n#define GPIO_MODE_INPUT 1\n#define GPIO_PULLUP_ENABLE 1\n"
                     "esp_err_t gpio_config(const gpio_config_t *c);\nesp_err_t gpio_set_level(int pin, uint32_t level);\n"
                     "int gpio_get_level(int pin);\n",
    "driver/spi_master.h": "#pragma once\n#include <stddef.h>\n#include \"esp_err.h\"\n#define SPI2_HOST 1\n#define SPI_DMA_CH_AUTO 3\n"
                           "typedef struct { int sclk_io_num, mosi_io_num, miso_io_num, quadwp_io_num, quadhd_io_num, max_transfer_sz; } spi_bus_config_t;\n"
                           "typedef struct { int mode, clock_speed_hz, spics_io_num, queue_size; } spi_device_interface_config_t;\n"
                           "typedef struct spi_dev *spi_device_handle_t;\n"
                           "typedef struct { size_t length; const void *tx_buffer; } spi_transaction_t;\n"
                           "esp_err_t spi_bus_initialize(int host, const spi_bus_config_t *b, int dma);\n"
                           "esp_err_t spi_bus_add_device(int host, const spi_device_interface_config_t *d, spi_device_handle_t *h);\n"
                           "esp_err_t spi_device_polling_transmit(spi_device_handle_t h, spi_transaction_t *t);\n",
    "esp_heap_caps.h": "#pragma once\n#include <stdlib.h>\n#define MALLOC_CAP_DMA 8\n"
                       "static inline void *heap_caps_malloc(size_t n, unsigned caps) { (void)caps; return malloc(n); }\n",
    "esp_log.h": "#pragma once\nstatic inline void log_sink(const char *tag, const char *fmt, ...) { (void)tag; (void)fmt; }\n"
                 "#define ESP_LOGE(tag, ...) log_sink(tag, __VA_ARGS__)\n#define ESP_LOGI(tag, ...) log_sink(tag, __VA_ARGS__)\n",
    "esp_timer.h": "#pragma once\n#include <stdint.h>\nint64_t esp_timer_get_time(void);\n",
    "freertos/FreeRTOS.h": "#pragma once\ntypedef unsigned TickType_t;\n#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))\n",
    "freertos/task.h": "#pragma once\nvoid vTaskDelay(TickType_t ticks);\n",
}

# The E1002's controller on the far side of the real driver: BUSY reads low (busy) for busy_ms of each refresh
# (command 0x12), and high otherwise, as its pull-up holds a panel that isn't there (no refresh ever starts).
SPECTRA6_HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "epd_panel.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
static int64_t now_us, busy_until_us;
static int64_t busy_ms;   /* a refresh's time: 0, a panel that never starts one */
static int dc;
static bool after_refresh_cmd;
int64_t esp_timer_get_time(void) { return now_us; }
void vTaskDelay(TickType_t ticks) { now_us += (int64_t)ticks * 1000; }
esp_err_t gpio_config(const gpio_config_t *c) { (void)c; return ESP_OK; }
esp_err_t gpio_set_level(int pin, uint32_t level) { if (pin == 11) dc = (int)level; return ESP_OK; }
int gpio_get_level(int pin) { assert(pin == 13); return now_us < busy_until_us ? 0 : 1; }
esp_err_t spi_bus_initialize(int host, const spi_bus_config_t *b, int dma) { (void)host; (void)b; (void)dma; return ESP_OK; }
esp_err_t spi_bus_add_device(int host, const spi_device_interface_config_t *d, spi_device_handle_t *h) {
    (void)host; (void)d; *h = NULL; return ESP_OK;
}
esp_err_t spi_device_polling_transmit(spi_device_handle_t h, spi_transaction_t *t) {
    (void)h;
    const uint8_t *b = t->tx_buffer;
    if (!dc) {
        after_refresh_cmd = b[0] == 0x12;
    } else if (after_refresh_cmd) {
        after_refresh_cmd = false;
        busy_until_us = now_us + busy_ms * 1000;   /* the refresh runs */
    }
    return ESP_OK;
}
int main(void) {
    const epd_panel_t *p = epd_panel_get();
    static uint8_t frame[800 / 2 * 480];
    assert(p->init() == ESP_OK);
    busy_ms = 19000;   /* a panel: its refresh holds BUSY low */
    assert(p->update(frame, NULL, true) == ESP_OK);
    busy_ms = 0;       /* none there (unplugged, dead): BUSY never goes low, nothing was shown */
    assert(p->update(frame, NULL, true) != ESP_OK);
    printf("PASS spectra6\n");
    return 0;
}
"""

class LinkEpaperStatusTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        out = Path(cls.temp.name)
        source = (ROOT / "main/epaper_status.c").read_text()
        start = source.index("// ---- Pixels (host-tested)")
        (out / "epaper_pixels.inc").write_text(source[start:source.index("// ---- Panel", start)])
        it8951 = (ROOT / "main/epd_it8951.c").read_text()
        pack = it8951[it8951.index("static void pack_gray16_row("):
                      it8951.index("static esp_err_t load_gray16(")]
        (out / "it8951_pack.inc").write_text(pack)
        dither = source[source.index("static void epd_dither("):
                        source.index("// ---- Status screen")]
        (out / "epaper_status_dither.inc").write_text(dither)
        cc = shlex.split(os.environ.get("CC", "cc"))
        cmd = [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(out),
               str(ROOT / "tests/link_epaper_status_harness.c"), "-o", str(out / "epaper.exe")]
        compiled = subprocess.run(cmd, capture_output=True, text=True)
        if compiled.returncode:
            raise AssertionError(compiled.stdout + compiled.stderr)
        cls.out = out

    def test_the_setup_prompt_takes_the_panel_until_it_is_on_it(self):
        # The status task (epd_task) with the panel and Link faked: a setup prompt waiting for its press is drawn over
        # an image and over a status that came in meanwhile, takes its press only once its refresh is done (a redraw
        # of its card with a new title included), and a refresh that failed is tried again on a timer rather than
        # leaving it unshown.
        source = (ROOT / "main/epaper_status.c").read_text()
        label = source[source.index("static const char *status_label("):]
        label = label[:label.index("\n}\n") + 3]
        task = source[source.index("// The pairing prompt is on the panel"):source.index("// ---- led_status.h")]
        image = source[source.index("// An image's refresh is starting"):
                       source.index("#if CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_UC8179 || CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_IT8951\nvoid led_status_draw_gray_begin")]
        set_state = source[source.index("void led_status_set_state("):source.index("void led_status_set_bench(")]
        harness = self.out / "epd_task.c"
        harness.write_text(EPD_TASK_HARNESS.replace("@LABEL@", label).replace("@TASK@", task)
                           .replace("@IMAGE@", image).replace("@SET_STATE@", set_state))
        cc = shlex.split(os.environ.get("CC", "cc"))
        binary = self.out / "epd_task"
        compiled = subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                                   "-I", str(ROOT / "main"), str(harness), "-o", str(binary)],
                                  capture_output=True, text=True)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        result = subprocess.run([str(binary)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_e1002_a_panel_that_never_starts_its_refresh_fails_it(self):
        # The real E1002 driver (epd_spectra6.c) against a faked controller: a panel's refresh holds BUSY low; with no
        # panel there BUSY stays high on its pull-up, and that refresh fails (as the 1.54G's does) instead of passing in
        # no time, so the setup prompt is never taken as on the panel (epd_task) and no press confirms it.
        fakes = self.out / "spectra6_fakes"
        for name, text in SPECTRA6_FAKES.items():
            (fakes / name).parent.mkdir(parents=True, exist_ok=True)
            (fakes / name).write_text(text)
        harness = self.out / "spectra6.c"
        harness.write_text(SPECTRA6_HARNESS)
        cc = shlex.split(os.environ.get("CC", "cc"))
        binary = self.out / "spectra6"
        compiled = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(fakes),
                                   "-I", str(ROOT / "main"), str(harness), str(ROOT / "main/epd_spectra6.c"),
                                   "-o", str(binary)], capture_output=True, text=True)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        result = subprocess.run([str(binary)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("PASS spectra6", result.stdout)

    def test_pixels(self):
        result = subprocess.run([str(self.out / "epaper.exe")], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_sticky_portrait_mapping(self):
        source = (ROOT / "main/epd_ssd1677.c").read_text()
        start = source.index("static void ssd1677_transpose_rows(")
        end = source.index("static void ssd1677_gray4_plane_rows(", start)
        harness = (self.out / "sticky_mapping.c")
        harness.write_text("#include <assert.h>\n#include <stdint.h>\n#include <stddef.h>\n"
                           "#include <string.h>\n" + source[start:end] + """
int main(void) {
    uint8_t src[16], dst[16];
    memset(src, 0xFF, sizeof(src));
    src[0] &= 0x7F;
    src[9] &= 0xEF;
    src[15] &= 0xFE;
    ssd1677_transpose_rows(dst, src, 0, 4, 8, 16);
    ssd1677_transpose_rows(dst + 8, src, 4, 4, 8, 16);
    assert(dst[0] == 0x7F && dst[1] == 0xFF);
    assert(dst[6] == 0xFF && dst[7] == 0xBF);
    assert(dst[14] == 0xFF && dst[15] == 0xFE);
    static uint8_t full_src[480 * 800 / 8], full_dst[480 * 800 / 8];
    memset(full_src, 0xFF, sizeof(full_src));
    full_src[0] &= 0x7F;
    full_src[799 * 60 + 59] &= 0xFE;
    full_src[200 * 60 + 2] &= 0xEF;
    for (int row = 0; row < 480; row += 40) {
        ssd1677_transpose_rows(full_dst + row * 100, full_src, row, 40, 480, 800);
    }
    assert(full_dst[0] == 0x7F);
    assert(full_dst[479 * 100 + 99] == 0xFE);
    assert(full_dst[19 * 100 + 25] == 0x7F);
    return 0;
}
""")
        cc = shlex.split(os.environ.get("CC", "cc"))
        binary = self.out / "sticky_mapping"
        compiled = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                                   str(harness), "-o", str(binary)], capture_output=True, text=True)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        result = subprocess.run([str(binary)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_sticky_gray4_planes(self):
        source = (ROOT / "main/epd_ssd1677.c").read_text()
        start = source.index("static void ssd1677_gray4_plane_rows(")
        end = source.index("static esp_err_t epd_frame(", start)
        harness = self.out / "sticky_gray4.c"
        harness.write_text("#include <assert.h>\n#include <stdint.h>\n#include <stddef.h>\n"
                           "#include <string.h>\n" + source[start:end] + """
int main(void) {
    uint8_t src[16] = {0xD8};
    uint8_t high[8], low[8];
    ssd1677_gray4_plane_rows(high, src, 0, 8, 8, 8, 1);
    ssd1677_gray4_plane_rows(low, src, 0, 8, 8, 8, 0);
    assert(high[0] == 0x7F && low[0] == 0x7F);
    assert(high[1] == 0xFF && low[1] == 0x7F);
    assert(high[2] == 0x7F && low[2] == 0xFF);
    assert(high[3] == 0xFF && low[3] == 0xFF);
    memset(src, 0, sizeof(src));
    ssd1677_gray4_plane_rows(high, src, 0, 8, 8, 8, 1);
    ssd1677_gray4_plane_rows(low, src, 0, 8, 8, 8, 0);
    for (int i = 0; i < 8; i++) assert(high[i] == 0xFF && low[i] == 0xFF);
    memset(src, 0xFF, sizeof(src));
    ssd1677_gray4_plane_rows(high, src, 0, 8, 8, 8, 1);
    ssd1677_gray4_plane_rows(low, src, 0, 8, 8, 8, 0);
    for (int i = 0; i < 8; i++) assert(high[i] == 0 && low[i] == 0);
    return 0;
}
""")
        cc = shlex.split(os.environ.get("CC", "cc"))
        binary = self.out / "sticky_gray4"
        compiled = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                                   str(harness), "-o", str(binary)], capture_output=True, text=True)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        result = subprocess.run([str(binary)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_an_image_refresh_reports_what_the_panel_did(self):
        source = (ROOT / "main/epaper_status.c").read_text()
        start = source.index("static bool draw_done(int gray_levels) {")
        end = source.index("#if CONFIG_HOMEHUB_LED_BACKEND_RETERMINAL_UC8179", start)
        harness = self.out / "draw_done.c"
        harness.write_text("""#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL (-1)
#define ESP_ERR_INVALID_STATE 0x103
#define portMAX_DELAY 0
#define EPD_W 8
#define EPD_H 8
#define EPD_FRAME_BYTES 8
#define FULL_REFRESH_EVERY 5
#define xSemaphoreTake(lock, wait) ((void)(lock), (void)(wait))
#define xSemaphoreGive(lock) ((void)(lock))
#define dither_gray4_planes(a, b, c, w, h, e) ((void)(a), (void)(b), (void)(c), (void)(e))
#define dither_gray4(a, b, w, h, e) ((void)(a), (void)(b), (void)(e))
typedef int led_state_t;
#define xTaskNotifyGive(task) ((void)(task))
typedef struct {
    esp_err_t (*update)(const uint8_t *frame, const uint8_t *prev, bool full);
    esp_err_t (*update_gray4)(const uint8_t *frame);
    esp_err_t (*update_gray4_planes)(const uint8_t *old_plane, const uint8_t *new_plane);
    esp_err_t (*update_gray16)(const uint8_t *luma);
} epd_panel_t;
static int s_panel_lock, s_lock, s_mutex, s_task, s_refreshes, s_fast_refreshes;
static led_state_t s_state;
static void image_over_prompt(void) {}
static bool prompt_waiting(led_state_t state) { (void)state; return false; }
static esp_err_t s_result;
static bool s_ready = true, s_image_mode, s_image_dirty;
static uint8_t s_canvas[EPD_W * EPD_H * 2], s_frame[EPD_FRAME_BYTES], s_shown_frame[EPD_FRAME_BYTES];
static uint8_t s_gray4_old[EPD_FRAME_BYTES], s_gray4_frame[EPD_FRAME_BYTES], *s_shown = s_shown_frame;
static int16_t s_err[2 * EPD_W];
static void epd_dither(void) {}
static esp_err_t update(const uint8_t *frame, const uint8_t *prev, bool full) {
    (void)frame; (void)prev; (void)full;
    s_refreshes++;
    return s_result;
}
static const epd_panel_t s_mono = {update, NULL, NULL, NULL}, *s_panel = &s_mono;
""" + source[start:end] + """
int main(void) {
    (void)s_fast_refreshes;
    /* Nothing staged since the last refresh (an empty image): nothing failed. */
    assert(led_status_draw_done() && s_refreshes == 0);
    s_image_mode = true;
    assert(led_status_draw_done() && s_refreshes == 0);
    /* A staged image the panel shows, then one it fails to. */
    s_image_dirty = true;
    assert(led_status_draw_done() && s_refreshes == 1 && !s_image_dirty);
    s_image_dirty = true;
    s_result = ESP_FAIL;
    assert(!led_status_draw_done() && s_refreshes == 2);
    return 0;
}
""")
        cc = shlex.split(os.environ.get("CC", "cc"))
        binary = self.out / "draw_done"
        compiled = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                                   str(harness), "-o", str(binary)], capture_output=True, text=True)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        result = subprocess.run([str(binary)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_sticky_touch_maps_screen_edges(self):
        board = (ROOT / "components/muse/boards/board_reterminal_sticky.c").read_text()
        start = board.index("static uint16_t sticky_touch_y(")
        end = board.index("static bool touch_read(", start)
        harness = self.out / "sticky_touch_y.c"
        harness.write_text("#include <assert.h>\n#include <stdint.h>\n#define SCREEN_H 800\n"
                           + board[start:end] + """
int main(void) {
    assert(sticky_touch_y(0) == 799);
    assert(sticky_touch_y(12) == 787);
    assert(sticky_touch_y(399) == 400);
    assert(sticky_touch_y(766) == 33);
    assert(sticky_touch_y(799) == 0);
    assert(sticky_touch_y(800) == 0);
    return 0;
}
""")
        cc = shlex.split(os.environ.get("CC", "cc"))
        binary = self.out / "sticky_touch_y"
        compiled = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                                   str(harness), "-o", str(binary)], capture_output=True, text=True)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        result = subprocess.run([str(binary)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_muse_images_dither_to_four_grays(self):
        ui = (ROOT / "components/muse/muse_ui.c").read_text()
        start = ui.index("static void dither_gray4_565(")
        end = ui.index("void muse_ui_image_done(", start)
        harness = self.out / "muse_dither_gray4.c"
        harness.write_text("#include <assert.h>\n#include <stdint.h>\n#include <stddef.h>\n"
                           "#include <string.h>\n" + ui[start:end] + """
#define W 64
#define H 32
static int level(uint16_t p) {
    for (int i = 0; i < 4; i++) {
        static const uint16_t g[4] = {0x0000, 0x52AA, 0xAD55, 0xFFFF};
        if (p == g[i]) return i;
    }
    return -1;
}
int main(void) {
    static uint16_t px[W * H];
    int16_t err[2 * (W + 2)];
    /* The four grays come through exactly. */
    const uint16_t exact[4] = {0x0000, 0x52AA, 0xAD55, 0xFFFF};
    for (int i = 0; i < 4; i++) {
        for (int k = 0; k < W * H; k++) px[k] = exact[i];
        dither_gray4_565(px, W, H, err);
        for (int k = 0; k < W * H; k++) assert(px[k] == exact[i]);
    }
    /* Mid gray (128) between two of them: a mix of 85 and 170 averaging 128. */
    for (int k = 0; k < W * H; k++) px[k] = 0x8410;
    dither_gray4_565(px, W, H, err);
    long sum = 0;
    int seen[4] = {0};
    for (int k = 0; k < W * H; k++) {
        int l = level(px[k]);
        assert(l >= 0);
        seen[l]++;
        sum += l * 85;
    }
    assert(seen[1] > 0 && seen[2] > 0 && seen[0] == 0 && seen[3] == 0);
    long avg = sum / (W * H);
    assert(avg >= 120 && avg <= 136);
    return 0;
}
""")
        cc = shlex.split(os.environ.get("CC", "cc"))
        binary = self.out / "muse_dither_gray4"
        compiled = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                                   str(harness), "-o", str(binary)], capture_output=True, text=True)
        self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
        result = subprocess.run([str(binary)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
