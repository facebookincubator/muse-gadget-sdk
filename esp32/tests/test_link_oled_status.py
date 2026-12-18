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

"""The ESP32-C3 0.42 inch OLED status backend in led_status.c.

The OLED's drawing and I2C writes run on the host against a fake bus.
"""

from __future__ import annotations

import os
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LED_C = ROOT / "main" / "led_status.c"
CC = shlex.split(os.environ.get("CC", "cc"))

HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "led_status.h"
#include "pixel_font.h"

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_SIZE 0x104
#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGE(tag, ...) ((void)(tag))
#define ESP_LOGI(tag, ...) ((void)(tag))
static const char *esp_err_to_name(esp_err_t e) { (void)e; return "err"; }
static const char *TAG = "test";
typedef struct { uint8_t r, g, b; } rgb_t;
typedef struct fake_dev *i2c_master_dev_handle_t;
#define CONFIG_HOMEHUB_BUTTON_LABEL "BOOT"

/* Every transfer the backend makes, and whether the next ones fail. */
static uint8_t g_tx[64][80];
static size_t g_tx_len[64];
static int g_tx_count;
static int g_fail_from = -1;
static struct fake_dev { int unused; } g_dev;

/* The bus and device the backend creates, and which step fails. */
typedef struct fake_bus *i2c_master_bus_handle_t;
typedef enum { I2C_CLK_SRC_DEFAULT = 1 } i2c_clock_source_t;
typedef enum { I2C_ADDR_BIT_LEN_7 = 7 } i2c_addr_bit_len_t;
typedef struct {
    int i2c_port, sda_io_num, scl_io_num;
    i2c_clock_source_t clk_source;
    int glitch_ignore_cnt;
    struct { unsigned enable_internal_pullup : 1; } flags;
} i2c_master_bus_config_t;
typedef struct {
    i2c_addr_bit_len_t dev_addr_length;
    uint16_t device_address;
    uint32_t scl_speed_hz;
} i2c_device_config_t;
static struct fake_bus { int unused; } g_bus;
static bool g_fail_bus, g_fail_dev;
static int g_buses, g_devs;
static esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t *cfg, i2c_master_bus_handle_t *bus) {
    (void)cfg;
    if (g_fail_bus) return ESP_FAIL;
    g_buses++;
    *bus = &g_bus;
    return ESP_OK;
}
static esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t bus, const i2c_device_config_t *cfg,
                                           i2c_master_dev_handle_t *dev);
static esp_err_t i2c_master_bus_rm_device(i2c_master_dev_handle_t dev);
static esp_err_t i2c_del_master_bus(i2c_master_bus_handle_t bus) {
    assert(bus == &g_bus && g_buses == 1);
    g_buses--;
    return ESP_OK;
}

static esp_err_t i2c_master_transmit(i2c_master_dev_handle_t dev, const uint8_t *buf,
                                     size_t len, int timeout_ms) {
    (void)timeout_ms;
    assert(dev == &g_dev);
    assert(len <= sizeof(g_tx[0]));
    int n = g_tx_count++;
    assert(n < 64);
    memcpy(g_tx[n], buf, len);
    g_tx_len[n] = len;
    return g_fail_from >= 0 && n >= g_fail_from ? ESP_FAIL : ESP_OK;
}

static esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t bus, const i2c_device_config_t *cfg,
                                           i2c_master_dev_handle_t *dev) {
    assert(bus == &g_bus);
    (void)cfg;
    if (g_fail_dev) return ESP_FAIL;
    g_devs++;
    *dev = &g_dev;
    return ESP_OK;
}
static esp_err_t i2c_master_bus_rm_device(i2c_master_dev_handle_t dev) {
    assert(dev == &g_dev && g_devs == 1);
    g_devs--;
    return ESP_OK;
}


#include "oled_defs.inc"
#include "oled_impl.inc"

static void reset_tx(void) { g_tx_count = 0; g_fail_from = -1; }

static bool lit(const uint8_t *fb, int x, int y) {
    return fb[(y / 8) * OLED_WIDTH + x] >> (y % 8) & 1;
}

/* One full frame: the window, then one data transfer per page. */
static void check_frame(int first) {
    assert(g_tx_count - first == 1 + OLED_XFER_PAGES);
    static const uint8_t window[] = {0x00, 0x21, 30, 101, 0x22, 1, 6};
    assert(g_tx_len[first] == sizeof(window));
    assert(memcmp(g_tx[first], window, sizeof(window)) == 0);
    for (int p = 0; p < OLED_XFER_PAGES; p++) {
        assert(g_tx_len[first + 1 + p] == 1 + OLED_WIDTH);
        assert(g_tx[first + 1 + p][0] == 0x40);
    }
}

static void check_init(void) {
    /* A failed bus, device or panel leaves nothing behind and draws nothing. */
    g_fail_bus = true;
    reset_tx();
    assert(!led_hw_init() && !s_oled && g_buses == 0 && g_devs == 0 && g_tx_count == 0);
    g_fail_bus = false;
    g_fail_dev = true;
    assert(!led_hw_init() && !s_oled && g_buses == 0 && g_devs == 0 && g_tx_count == 0);
    g_fail_dev = false;
    g_fail_from = 0;
    assert(!led_hw_init() && !s_oled && g_buses == 0 && g_devs == 0 && g_tx_count == 1);
    reset_tx();
    oled_show_state(LED_STATE_BOOT);
    led_hw_set_title("name");
    assert(g_tx_count == 0);

    /* The panel's setup in one command run and a cleared window. */
    memset(s_oled_fb, 0, sizeof(s_oled_fb));
    s_oled_status = NULL;
    reset_tx();
    assert(led_hw_init() && s_oled == &g_dev && g_buses == 1 && g_devs == 1);
    /* The setup leaves the panel on: display-on (0xAF) after any display-off (0xAE),
       sent as commands before the first frame. */
    assert(g_tx_len[0] > 1 && g_tx[0][0] == 0x00);
    int on = -1, off = -1;
    for (size_t i = 1; i < g_tx_len[0]; i++) {
        if (g_tx[0][i] == 0xAF) on = (int)i;
        if (g_tx[0][i] == 0xAE) off = (int)i;
    }
    assert(on > off);
    check_frame(1);
    for (int p = 0; p < OLED_XFER_PAGES; p++) {
        for (int x = 0; x < OLED_WIDTH; x++) assert(g_tx[2 + p][1 + x] == 0);
    }
}

int main(void) {
    memset(s_oled_fb, 0, sizeof(s_oled_fb));
    check_init();

    /* The status draws once and isn't written again while it stays. */
    reset_tx();
    oled_show_state(LED_STATE_BOOT);
    check_frame(0);
    oled_show_state(LED_STATE_BOOT);
    assert(g_tx_count == 1 + OLED_XFER_PAGES);

    /* The frame buffer's top row lands 6 rows down, in the first page sent. */
    memset(s_oled_fb, 0, sizeof(s_oled_fb));
    s_oled_fb[0] = 0x01;                      /* x 0, y 0 */
    s_oled_fb[4 * OLED_WIDTH + 71] = 0x80;    /* x 71, y 39 */
    s_oled_dirty = true;
    reset_tx();
    oled_flush();
    check_frame(0);
    assert(g_tx[1][1 + 0] == 1 << 6);
    assert(g_tx[1 + 5][1 + 71] == 1 << 5);    /* row 39 + 6 = 45: page 5, bit 5 */

    /* A failed write is retried on the next frame, then stops. */
    memset(s_oled_fb, 0, sizeof(s_oled_fb));
    s_oled_status = NULL;
    reset_tx();
    g_fail_from = 2;
    oled_show_state(LED_STATE_PAIRING_CONFIRM_REQUIRED);
    assert(g_tx_count == 3 && s_oled_dirty && s_oled_failed);
    g_fail_from = -1;
    int before = g_tx_count;
    oled_show_state(LED_STATE_PAIRING_CONFIRM_REQUIRED);
    check_frame(before);
    assert(!s_oled_dirty && !s_oled_failed);
    before = g_tx_count;
    oled_show_state(LED_STATE_PAIRING_CONFIRM_REQUIRED);
    assert(g_tx_count == before);

    /* The confirm prompt says which button, wrapped at a space. */
    static uint8_t want[sizeof(s_oled_fb)], got[sizeof(s_oled_fb)];
    memcpy(got, s_oled_fb, sizeof(got));
    memset(s_oled_fb, 0, sizeof(s_oled_fb));
    oled_draw_line(0, "Press BOOT", 10);
    oled_draw_line(1, "to confirm", 10);
    memcpy(want, s_oled_fb, sizeof(want));
    assert(memcmp(got, want, sizeof(got)) == 0);

    /* An update's prompt with the cue has its own words: never the setup prompt's. */
    reset_tx();
    assert(oled_show_update_prompt() && g_tx_count == 1 + OLED_XFER_PAGES);
    memcpy(got, s_oled_fb, sizeof(got));
    memset(s_oled_fb, 0, sizeof(s_oled_fb));
    oled_draw_line(0, "Press BOOT", 10);
    oled_draw_line(1, "to update", 9);
    assert(memcmp(got, s_oled_fb, sizeof(got)) == 0);
    assert(oled_show_state(LED_STATE_PAIRING_CONFIRM_REQUIRED) && strcmp(s_oled_status, "Press BOOT to confirm") == 0);

    /* Every state has words, and they fit the screen's two status lines. */
    for (int st = LED_STATE_BOOT; st <= LED_STATE_ERROR; st++) {
        const char *label = OLED_LABELS[st];
        assert(label && *label);
        int len = (int)strlen(label);
        assert(len <= 2 * OLED_COLS);
    }

    /* The name goes on lines 2 and 3 and leaves the status alone; a long or
       non-ASCII name is cut off and shown as '?', never drawn out of bounds. */
    memset(s_oled_fb, 0, sizeof(s_oled_fb));
    oled_draw_line(0, "Connected", 9);
    memcpy(want, s_oled_fb, 2 * OLED_WIDTH);
    reset_tx();
    led_hw_set_title("A very long agent name that does not fit \xe2\x9c\x93");
    check_frame(0);
    assert(memcmp(s_oled_fb, want, 2 * OLED_WIDTH) == 0);
    bool any = false;
    for (int y = 2 * OLED_LINE_H; y < OLED_HEIGHT; y++) {
        for (int x = 0; x < OLED_WIDTH; x++) any |= lit(s_oled_fb, x, y);
    }
    assert(any);
    memcpy(got, s_oled_fb, sizeof(got));
    memset(s_oled_fb, 0, sizeof(s_oled_fb));
    oled_draw_line(0, "Connected", 9);
    oled_draw_line(2, "A very long", 11);
    oled_draw_line(3, "agent name t", 12);
    assert(memcmp(got, s_oled_fb, sizeof(got)) == 0);
    oled_clear_lines(2, 2);
    oled_draw_line(2, "\xe2\x9c\x93", 3);
    memcpy(got, s_oled_fb, sizeof(got));
    oled_clear_lines(2, 2);
    oled_draw_line(2, "???", 3);
    assert(memcmp(got, s_oled_fb, sizeof(got)) == 0);

    /* Clearing the name blanks lines 2 and 3. */
    led_hw_set_title("");
    for (int y = 2 * OLED_LINE_H; y < OLED_HEIGHT; y++) {
        for (int x = 0; x < OLED_WIDTH; x++) assert(!lit(s_oled_fb, x, y));
    }

    /* A first setup's confirmation and a re-setup's alike: one press, once its words are on the panel (the prompt
     * takes its press only then): not while the writes fail, at once when they go through. */
    reset_tx();
    assert(oled_show_state(LED_STATE_BOOT));
    g_fail_from = 0;
    assert(!oled_show_state(LED_STATE_PAIRING_CONFIRM_REQUIRED));
    assert(strcmp(s_oled_status, "Press BOOT to confirm") == 0);
    reset_tx();
    assert(oled_show_state(LED_STATE_PAIRING_CONFIRM_REQUIRED));
    puts("ok");
    return 0;
}
"""


# The confirm cue on a light (led_status.c's breathe_cue, cue_lit, cue_covered) with the light and Link faked: each
# prompt takes its press from the cue's first visible output (the first step that isn't dark, written, in either half
# of a breath), never on a failed write; a voice or volume frame over it, or a write that fails once it shows, hides
# it, and the cue's next output shows it as a new showing.
CUE_HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef struct { uint8_t r, g, b; } rgb_t;
static const rgb_t COLOR_OFF = {0, 0, 0};
static inline rgb_t connected_dark(void) { return COLOR_OFF; }
typedef unsigned TickType_t;
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
/* The light: each write, and whether writes fail. */
static bool fail;
static int lit_writes;
#if !defined(XVF3800_RING) && !defined(SATELLITE1_RING)
static bool led_hw_set_color(rgb_t c) {
    if (fail) return false;
    lit_writes += c.r || c.g || c.b;
    return true;
}
#endif
/* Link and the update's prompt (link_pairing.c, muse_local_press.c), modelled: an arming per presentation, a hiding
 * undoes it; the update's showings. */
static bool presented;
static int armings, update_showings;
static void link_pairing_prompt_presented(void) { armings += !presented; presented = true; }
static void link_pairing_prompt_hidden(void) { presented = false; }
static uint32_t muse_local_press_prompt_gen(void) { return 1; }
static void muse_local_press_light_shown(uint32_t gen) { (void)gen; update_showings++; }
/* The steps' waits: what was shown before each, and the wait after which the writes go through again. A panel that
 * scans its frame buffer scans it once per step here. */
static int delays, armed_at = -1, armings_before, recover_at = -1;
static volatile uint32_t s_lcd_scans;
static void vTaskDelay(TickType_t t) {
    (void)t;
    if (armings > armings_before && armed_at < 0) armed_at = delays;
    if (++delays == recover_at) fail = false;
    s_lcd_scans++;
}
@LCD@
@SCANS@
@CUE@
@DIM@
@VOICE@
static const rgb_t BLUE = {0, 0, 80};
/* The breath's first step that isn't dark: on a status screen, the first whose bar colour isn't black once encoded.
 * On a panel that scans its frame buffer, the cue shows two scans (here two steps) later. */
#ifndef FIRST_LIT
#define FIRST_LIT 1
#endif
#ifndef SCAN_STEPS
#define SCAN_STEPS 0
#endif
static void reset(void) { delays = lit_writes = 0; armed_at = recover_at = -1; armings_before = armings; fail = false; }
int main(void) {
    s_cue_setup = s_cue_update = true;
    reset();
    breathe_cue(BLUE, 2000, cue_lit, cue_covered);
    assert(armings == 1 && update_showings == 1 && armed_at == FIRST_LIT);   /* at the first step that isn't dark */
    breathe_cue(BLUE, 2000, cue_lit, cue_covered);
    assert(armings == 1 && update_showings == 1);                    /* the same showing, breathing on */
    cue_covered();                                                    /* the volume takes the light */
    assert(!presented && !s_prompt_shown);
    reset();
    fail = true;                                                      /* the light's writes fail: nothing shows */
    breathe_cue(BLUE, 2000, cue_lit, cue_covered);
    assert(armings == 1 && update_showings == 1 && !lit_writes);
    reset();
    breathe_cue(BLUE, 2000, cue_lit, cue_covered);                                 /* back: a new showing at its first output */
    assert(armings == 2 && update_showings == 2 && armed_at == FIRST_LIT);
    cue_covered();
    reset();
    fail = true; recover_at = 30;                                     /* the rising half's writes fail, then work */
    breathe_cue(BLUE, 2000, cue_lit, cue_covered);
    assert(armings == 3 && update_showings == 3 && armed_at == 30 + SCAN_STEPS);   /* the falling half's first output */
    fail = true;                         /* on show, the next breath's writes fail from its dark first step: maybe dark */
    breathe_cue(BLUE, 2000, cue_lit, cue_covered);
    assert(!presented && !s_prompt_shown && armings == 3 && update_showings == 3);   /* off show */
    reset();
    breathe_cue(BLUE, 2000, cue_lit, cue_covered);                    /* the writes work again: a new showing */
    assert(armings == 4 && update_showings == 4 && armed_at == FIRST_LIT);
#ifdef XVF3800_RING
    cue_covered();
    reset();
    s_ring_powered = false; power_from = 5;                           /* the XMOS booting: no ring power until then */
    breathe_cue(BLUE, 2000, cue_lit, cue_covered);
    assert(armings == 5 && armed_at == 5 && lit_writes > 5);          /* colours taken before it showed nothing */
    cue_covered();
    rgb_t voice[RING_LEDS] = {{0, 80, 0}};
    assert(ring_show(voice) && effect == XVF3800_LED_RING);          /* a voice frame's ring takes the light */
    reset();
    effect_from = 12;                                                 /* the switch back to one colour fails till then */
    breathe_cue(BLUE, 2000, cue_lit, cue_covered);
    assert(armings == 6 && armed_at == 12);
#endif
#ifdef SATELLITE1_RING
    /* Satellite1's 24-LED RMT ring: a failed pixel write on the last LED or a failed refresh arms nothing;
     * voice_render() covering states (wake-word flash, volume arc, active voice) each disarm via cue_covered(). */
    cue_covered();
    reset();
    fail_pixel_at = 23;
    breathe_cue(BLUE, 2000, cue_lit, cue_covered);
    assert(armings == 4 && !presented && !s_prompt_shown);            /* 24th LED write failed: nothing armed */
    fail_pixel_at = -1;
    fail_refresh = true;
    breathe_cue(BLUE, 2000, cue_lit, cue_covered);
    assert(armings == 4 && !presented && !s_prompt_shown);            /* refresh failed: nothing armed */
    fail_refresh = false;
    reset();
    breathe_cue(BLUE, 2000, cue_lit, cue_covered);
    assert(armings == 5 && armed_at == FIRST_LIT && presented && s_prompt_shown);
    /* Wake-word toggle flash covers the confirm cue and disarms it. */
    s_wake_until = now_us + 1000; s_wake_on = true;
    assert(voice_render() && !presented && !s_prompt_shown);
    s_wake_until = 0;
    reset();
    breathe_cue(BLUE, 2000, cue_lit, cue_covered);
    assert(armings == 6 && presented && s_prompt_shown);
    /* Volume arc covers the confirm cue and disarms it. */
    s_volume_until = now_us + 1000; s_volume = 50;
    assert(voice_render() && !presented && !s_prompt_shown);
    s_volume_until = 0;
    reset();
    breathe_cue(BLUE, 2000, cue_lit, cue_covered);
    assert(armings == 7 && presented && s_prompt_shown);
    /* Active voice state covers the confirm cue and disarms it; idle hands the ring back. */
    s_voice = LED_VOICE_LISTENING;
    assert(voice_render() && !presented && !s_prompt_shown);
    s_voice = LED_VOICE_IDLE;
    assert(!voice_render());
    reset();
    breathe_cue(BLUE, 2000, cue_lit, cue_covered);
    assert(armings == 8 && presented && s_prompt_shown);
#endif
    /* Two prompts, one cue: the one whose cue is up keeps it; the other waits unshown (a press under the cue is never
     * its) and gets the cue, a new showing, once that one is over. Asking at once: the update's. */
    cue_covered();
    s_cue_setup = s_cue_update = false;
    int a = armings, u = update_showings;
    cue_take(true, false);                                            /* the setup prompt */
    reset();
    breathe_cue(BLUE, 2000, cue_lit, cue_covered);
    assert(armings == a + 1 && update_showings == u && presented);
    cue_take(true, true);                                             /* an update asks meanwhile */
    breathe_cue(BLUE, 2000, cue_lit, cue_covered);
    assert(update_showings == u && !s_prompt_shown && armings == a + 1);   /* still the setup's */
    cue_take(false, true);                                            /* the setup's over */
    breathe_cue(BLUE, 2000, cue_lit, cue_covered);
    assert(update_showings == u + 1 && s_prompt_shown);               /* the update's, a new showing */
    presented = false;
    cue_take(true, true);                                             /* a setup asks meanwhile */
    breathe_cue(BLUE, 2000, cue_lit, cue_covered);
    assert(armings == a + 1 && !presented && s_prompt_shown);         /* still the update's */
    cue_take(true, false);                                            /* the update's over */
    assert(!s_prompt_shown);
    breathe_cue(BLUE, 2000, cue_lit, cue_covered);
    assert(armings == a + 2 && presented && update_showings == u + 1);   /* the setup's, a new showing */
    cue_take(false, false);
    s_cue_setup = s_cue_update = false;
    cue_take(true, true);                                             /* both at once: the update's */
    assert(s_cue_update && !s_cue_setup);
    return 0;
}
"""


XVF3800_FAKES = r"""
typedef int esp_err_t;
#define ESP_OK 0
#define RING_LEDS 12
#define XVF3800_LED_SOLID 3
#define XVF3800_LED_RING 5
/* The XMOS: the colour and ring writes fail with the light's; the ring's power, and the effect switch, fail before
 * the steps power_from and effect_from. */
static int power_from, effect_from, effect = -1;
static esp_err_t xvf3800_ring_power(bool on) { (void)on; return delays < power_from ? -1 : ESP_OK; }
static esp_err_t xvf3800_led_effect(uint8_t e) {
    if (delays < effect_from) return -1;
    effect = e;
    return ESP_OK;
}
static esp_err_t xvf3800_led_colour(uint8_t r, uint8_t g, uint8_t b) {
    if (fail) return -1;
    lit_writes += r || g || b;
    return ESP_OK;
}
static esp_err_t xvf3800_led_ring(const uint8_t *rgb, size_t leds) { (void)rgb; (void)leds; return fail ? -1 : ESP_OK; }
"""


SATELLITE1_FAKES = r"""
#include <math.h>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
typedef int esp_err_t;
#define ESP_OK 0
#define RING_LEDS 24
typedef void *led_strip_handle_t;
static int strip_sentinel;
static int fail_pixel_at = -1;
static bool fail_refresh;
static int pixels_lit;
static esp_err_t led_strip_set_pixel(led_strip_handle_t s, int idx, uint8_t r, uint8_t g, uint8_t b) {
    (void)s;
    if (fail || idx == fail_pixel_at) return -1;
    if (r || g || b) pixels_lit++;
    return ESP_OK;
}
static esp_err_t led_strip_refresh(led_strip_handle_t s) {
    (void)s;
    if (fail || fail_refresh) return -1;
    if (pixels_lit) { lit_writes++; pixels_lit = 0; }
    return ESP_OK;
}
typedef enum {
    LED_VOICE_IDLE, LED_VOICE_LISTENING, LED_VOICE_TRANSCRIBING, LED_VOICE_THINKING,
    LED_VOICE_BUFFERING, LED_VOICE_SPEAKING, LED_VOICE_ERROR,
} led_voice_t;
static const rgb_t COLOR_BLUE = {0, 0, 80};
static const rgb_t COLOR_GREEN = {0, 80, 0};
static const rgb_t COLOR_RED = {80, 0, 0};
static void *s_mutex = (void *)1;
#define portMAX_DELAY 0
static void xSemaphoreTake(void *m, int t) { (void)m; (void)t; }
static void xSemaphoreGive(void *m) { (void)m; }
static int64_t now_us = 1000000;
static int64_t esp_timer_get_time(void) { return now_us; }
static void led_wait(int ms) { (void)ms; }
static led_voice_t s_voice = LED_VOICE_IDLE;
static float s_level = 0.5f;
static int s_volume = 50;
static int64_t s_volume_until, s_wake_until;
static bool s_wake_on;
"""


def _between(source: str, start: str, end: str) -> str:
    i = source.index(start)
    return source[i:source.index(end, i)]


class LinkOledStatusTest(unittest.TestCase):

    def test_oled_drawing_and_writes(self) -> None:
        source = LED_C.read_text()
        defs = _between(source, "// ESP32-C3 with a 0.42 inch SSD1306 OLED",
                        "#elif CONFIG_HOMEHUB_LED_BACKEND_IDEASPARK_ST7789")
        impl = _between(source, "// The LED task does all the drawing",
                        "#elif CONFIG_HOMEHUB_DISPLAY\nstatic esp_lcd_panel_handle_t")
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            (out / "oled_defs.inc").write_text(defs)
            (out / "oled_impl.inc").write_text(impl)
            harness = out / "oled_harness.c"
            harness.write_text(HARNESS)
            exe = out / "oled"
            cmd = [*CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                   "-I", str(out), "-I", str(ROOT / "main"), str(harness),
                   str(ROOT / "main" / "pixel_font.c"), "-o", str(exe)]
            compiled = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_a_confirm_cue_takes_its_press_from_its_first_visible_output(self) -> None:
        source = LED_C.read_text()
        cue = _between(source, "static volatile bool s_prompt_shown;", "#if CONFIG_HOMEHUB_LED_BACKEND_PWM_RGB")
        dim = _between(source, "// True if a colour that isn't dark went out;", "static void breathe(rgb_t c,")
        # A status screen's bars (the ideaspark: RGB565 high byte first): a dim step that encodes to black isn't lit.
        level = next(line for line in source.splitlines() if line.startswith("#define LCD_FULL_LEVEL"))
        lcd = ("#define CONFIG_HOMEHUB_DISPLAY 1\n" + level + "\n"
               "static uint16_t lcd_from_be(uint16_t px) { return px; }\n"
               + _between(source, "// A colour in the panel's pixel format.", "static bool dot_cell_set("))
        # The SenseCAP Indicator's direct RGB panel scans its frame buffer itself: a step written there shows once a
        # whole scan has carried it.
        scans = _between(source, "#if CONFIG_HOMEHUB_LED_BACKEND_SENSECAP_ST7701\nstatic bool led_hw_scans(",
                         "// True if a colour that isn't dark went out;")
        # The reSpeaker XVF3800's ring (its XMOS drives the LEDs): a colour shows only once the ring is powered and
        # set to show it; a write the XMOS refuses, or the effect switch failing, shows nothing.
        xvf = (XVF3800_FAKES + _between(source, "// The XVF3800 drives the 12 WS2812 LEDs itself",
                                        "// Connected: green for a moment"))
        # The Satellite1's 24-LED WS2812 ring (driven directly over RMT): a colour shows only once all 24 pixels are
        # written and refreshed, and voice_render() covering states (wake flash, volume arc, active voice) disarm.
        sat1_hdr = "#elif CONFIG_HOMEHUB_LED_BACKEND_VOICE_RING || CONFIG_HOMEHUB_LED_BACKEND_RESPEAKER_LITE || CONFIG_HOMEHUB_LED_BACKEND_SATELLITE1\n"
        sat1 = (SATELLITE1_FAKES
                + _between(source, sat1_hdr + "static led_strip_handle_t s_strip = NULL;",
                           "// Connected: green for a moment")[len(sat1_hdr):].replace("s_strip = NULL;", "s_strip = &strip_sentinel;"))
        voice = _between(source,
                         "#if CONFIG_HOMEHUB_VOICE && (CONFIG_HOMEHUB_LED_BACKEND_VOICE_RING || CONFIG_HOMEHUB_LED_BACKEND_RESPEAKER_LITE || CONFIG_HOMEHUB_LED_BACKEND_XVF3800 || CONFIG_HOMEHUB_LED_BACKEND_SATELLITE1)",
                         "// The bench cue is the lowest priority:")
        # Verify led_task() invokes voice_render() for Satellite1 too (cue_covered() inside voice_render() disarms).
        task = _between(source, "static void led_task(void *arg) {", "switch (state) {")
        self.assertIn("CONFIG_HOMEHUB_LED_BACKEND_SATELLITE1", task)
        self.assertNotIn("s_prompt_shown = false;", task)
        rgb = ["-DCONFIG_HOMEHUB_LED_BACKEND_SENSECAP_ST7701=1", "-DFIRST_LIT=4", "-DSCAN_STEPS=2"]
        sat1_flags = ["-DSATELLITE1_RING", "-DCONFIG_HOMEHUB_VOICE=1", "-DCONFIG_HOMEHUB_LED_BACKEND_SATELLITE1=1"]
        for name, prefix, vsrc, flags, libs in (
            ("light", "", "", [], []),
            ("bars", lcd, "", ["-DFIRST_LIT=2"], []),
            ("scanned bars", lcd, "", rgb, []),
            ("xvf3800", xvf, "", ["-DXVF3800_RING"], []),
            ("satellite1", sat1, voice, sat1_flags, ["-lm"]),
        ):
            with self.subTest(name), tempfile.TemporaryDirectory() as tmp:
                harness = Path(tmp) / "cue.c"
                harness.write_text(CUE_HARNESS.replace("@LCD@", prefix).replace("@SCANS@", scans)
                                   .replace("@CUE@", cue).replace("@DIM@", dim).replace("@VOICE@", vsrc))
                exe = Path(tmp) / "cue"
                compiled = subprocess.run([*CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                                           "-Wno-unused-variable", *flags, str(harness), *libs, "-o", str(exe)],
                                          capture_output=True, text=True)
                self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
                result = subprocess.run([str(exe)], capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_a_light_that_fails_to_start_takes_no_confirm_press(self) -> None:
        # led_status_init() on a light or panel that fails to start: neither Link's setup prompt nor an update over
        # Bluetooth is ever on show, so no press confirms either (an update's hook says "not on show").
        source = LED_C.read_text()
        init = _between(source, "static __attribute__((unused)) bool led_update_prompt_shown(void) {",
                        "void led_status_set_state(led_state_t state) {")
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
typedef struct { uint8_t r, g, b; } rgb_t;
static const rgb_t COLOR_ORANGE = {80, 40, 0};
static volatile bool s_prompt_shown;
static bool late_prompt, hw_ok;
static bool (*update_on_show)(void);
static int tasks;
static void *s_mutex, *s_task;
static void link_pairing_set_late_prompt(void) { late_prompt = true; }
static void muse_local_press_set_shown(bool (*shown)(void)) { update_on_show = shown; }
static bool led_hw_init(void) { return hw_ok; }
static void led_hw_set_color(rgb_t c) { (void)c; }
static void *xSemaphoreCreateMutex(void) { return (void *)1; }
static void led_task(void *arg) { (void)arg; }
static int xTaskCreate(void (*f)(void *), const char *n, uint32_t st, void *a, int p, void **out) {
    (void)f; (void)n; (void)st; (void)a; (void)p; (void)out;
    return ++tasks;
}
@INIT@
int main(void) {
    assert(!led_status_init() && late_prompt && !tasks);
    assert(update_on_show && !update_on_show());   /* a light that never started shows no update's cue */
    hw_ok = true;
    assert(led_status_init() && tasks == 1 && !update_on_show());
    s_prompt_shown = true;   /* its cue on the light */
    assert(update_on_show());
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            c = Path(tmp) / "init.c"
            c.write_text(harness.replace("@INIT@", init))
            exe = Path(tmp) / "init"
            compiled = subprocess.run([*CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                                       str(c), "-o", str(exe)], capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_helper_parses(self) -> None:
        helper = ROOT / "tools" / "board.sh"
        result = subprocess.run(["bash", "-n", str(helper)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        usage = subprocess.run(["bash", str(helper), "--help"], capture_output=True, text=True)
        self.assertEqual(usage.returncode, 0, usage.stderr)
        self.assertIn("c3-oled-042", usage.stdout)
        self.assertIn("waveshare-s3-epaper-154g", usage.stdout)


if __name__ == "__main__":
    unittest.main()
