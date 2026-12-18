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

"""The Cardputer v1.1 board's keyboard and shared GPIO43, compiled against host fakes.

The fakes route pins as ESP-IDF v6.0.3 does: setting up a channel connects its
pins through the GPIO matrix, enabling or disabling one routes nothing, and
disabling the speaker drops what its DMA ring still holds (esp_driver_i2s
i2s_std.c, i2s_pdm.c, i2s_common.c). A fake clock plays queued speaker audio
in real time. The key matrix fake is M5Cardputer's IOMatrix wiring: row select
on GPIO8/9/11, columns on GPIO13/15/3/4/5/6/7, each physical key at its
Keyboard.h legend.
"""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
BOARD = ROOT / 'components/muse/boards/board_m5stack_cardputer_v11.c'


def drop_function(source, name):
    """The source without the static function `name` (its signature through its closing brace)."""
    match = re.search(r'^static [^\n;]*\b' + name + r'\(', source, re.M)
    brace = source.index('{', match.end())
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[:match.start()] + source[end:]


def board_core():
    """The board file from its first definition up to power_off(), without its display and GPIO setup."""
    source = BOARD.read_text()
    start = source.index('static const char *TAG')
    source = source[start:source.index('static esp_err_t power_off(void)')]
    for name in ('keyboard_init', 'init', 'display_start', 'display_lock', 'set_brightness',
                 'panel_sleep', 'display_pause'):
        source = drop_function(source, name)
    return source


FAKES = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_INVALID_SIZE 0x104
#define ESP_RETURN_ON_ERROR(x, tag, msg) do { esp_err_t e_ = (x); if (e_ != ESP_OK) return e_; } while (0)

typedef int gpio_num_t;
typedef void *esp_lcd_panel_handle_t;
#define GPIO_NUM_0 0
#define GPIO_NUM_3 3
#define GPIO_NUM_4 4
#define GPIO_NUM_5 5
#define GPIO_NUM_6 6
#define GPIO_NUM_7 7
#define GPIO_NUM_8 8
#define GPIO_NUM_9 9
#define GPIO_NUM_11 11
#define GPIO_NUM_13 13
#define GPIO_NUM_15 15
#define GPIO_NUM_33 33
#define GPIO_NUM_34 34
#define GPIO_NUM_35 35
#define GPIO_NUM_36 36
#define GPIO_NUM_37 37
#define GPIO_NUM_38 38
#define GPIO_NUM_41 41
#define GPIO_NUM_42 42
#define GPIO_NUM_43 43
#define GPIO_NUM_46 46

/* GPIO matrix output signals (distinct values; the real ones are in soc/gpio_sig_map.h). */
enum { NO_SIGNAL, I2S0O_WS_OUT_IDX, I2S0I_WS_OUT_IDX, I2S1O_WS_OUT_IDX, I2S1I_WS_OUT_IDX };
static int pin_signal[49];
static void esp_rom_gpio_connect_out_signal(int gpio, int sig, bool inv, bool oen)
{
    (void)inv; (void)oen;
    pin_signal[gpio] = sig;
}

/* Key matrix: 74HC138 row select on 8/9/11, columns read on 13/15/3/4/5/6/7, low = pressed. */
static int out_level[49];
static bool key_down[4][14];   /* [y][x] as in M5Cardputer's Keyboard.h */
static const int COLUMN_PINS[7] = {13, 15, 3, 4, 5, 6, 7};
static void gpio_set_level(int pin, int level) { out_level[pin] = level; }
static int gpio_get_level(int pin)
{
    if (pin == 0) return 1;   /* GO is the fake muse_gpio_button below */
    int row = out_level[8] | out_level[9] << 1 | out_level[11] << 2;
    for (int j = 0; j < 7; ++j) {
        if (COLUMN_PINS[j] != pin) continue;
        int x = row > 3 ? 2 * j : 2 * j + 1;   /* IOMatrix's X_map_chart: x_1 rows 4-7, x_2 rows 0-3 */
        int y = 3 - (row > 3 ? row - 4 : row);
        return key_down[y][x] ? 0 : 1;
    }
    return 1;
}
static void esp_rom_delay_us(int us) { (void)us; }

typedef struct { bool pressed; uint32_t up_seq; } muse_gpio_button_t;
static unsigned go_next;   /* GO's next debounced edge */

/* FreeRTOS: one mutex whose holder a test can play. */
typedef int *SemaphoreHandle_t;
static int the_mutex, mutex_depth;
#define pdTRUE 1
#define portMAX_DELAY -1
#define pdMS_TO_TICKS(ms) (ms)   /* a 1 ms tick */
static SemaphoreHandle_t xSemaphoreCreateMutex(void) { return &the_mutex; }
static int xSemaphoreTake(SemaphoreHandle_t m, int ticks) { (void)ticks; assert(m); assert(!mutex_depth++); return pdTRUE; }   /* configASSERT; no re-entry */
static void xSemaphoreGive(SemaphoreHandle_t m) { (void)m; assert(mutex_depth--); }
static int64_t now_us;
static int64_t esp_timer_get_time(void) { return now_us; }
static void vTaskDelay(int ticks) { now_us += (int64_t)ticks * 1000; }

/* I2S as ESP-IDF v6.0.3 routes it. */
typedef enum { I2S_NUM_0, I2S_NUM_1 } i2s_port_t;
enum { I2S_ROLE_MASTER };
enum { I2S_DATA_BIT_WIDTH_16BIT = 16 };
enum { I2S_SLOT_MODE_MONO = 1, I2S_SLOT_MODE_STEREO = 2 };
#define I2S_GPIO_UNUSED -1
/* The speaker's DMA ring as ESP-IDF runs it: 6 buffers of 240 frames (15 ms each) sent round and round from
 * enable; a write fills the buffer DMA has just sent (waiting for one if none is free), so it plays one ring later. */
#define DESC_FRAMES 240
#define DESC_US 15000
#define RING_DESCS 6
struct chan { int port; bool tx, enabled; int64_t t0_us, audio_end_us; long cursor; };
typedef struct chan *i2s_chan_handle_t;
static struct chan chans[4];
static int nchans;
typedef struct { int id, role; unsigned dma_desc_num, dma_frame_num; bool auto_clear; } i2s_chan_config_t;
#define I2S_CHANNEL_DEFAULT_CONFIG(i, r) ((i2s_chan_config_t){ .id = (i), .role = (r), .dma_desc_num = 6, .dma_frame_num = 240 })
static esp_err_t i2s_new_channel(const i2s_chan_config_t *cfg, i2s_chan_handle_t *tx, i2s_chan_handle_t *rx)
{
    if (tx) { chans[nchans] = (struct chan){ cfg->id, true, false, 0, 0, 0 }; *tx = &chans[nchans++]; }
    if (rx) { chans[nchans] = (struct chan){ cfg->id, false, false, 0, 0, 0 }; *rx = &chans[nchans++]; }
    return ESP_OK;
}
typedef struct { int rate; } clk_cfg_t;
typedef struct { int bits, mode; } slot_cfg_t;
typedef struct { int mclk, bclk, ws, dout, din; } i2s_std_gpio_config_t;
typedef struct { clk_cfg_t clk_cfg; slot_cfg_t slot_cfg; i2s_std_gpio_config_t gpio_cfg; } i2s_std_config_t;
typedef struct { int clk, din; } i2s_pdm_rx_gpio_config_t;
typedef struct { clk_cfg_t clk_cfg; slot_cfg_t slot_cfg; i2s_pdm_rx_gpio_config_t gpio_cfg; } i2s_pdm_rx_config_t;
#define I2S_STD_CLK_DEFAULT_CONFIG(r) { .rate = (r) }
#define I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(b, m) { .bits = (b), .mode = (m) }
#define I2S_PDM_RX_CLK_DEFAULT_CONFIG(r) { .rate = (r) }
#define I2S_PDM_RX_SLOT_DEFAULT_CONFIG(b, m) { .bits = (b), .mode = (m) }
/* Master TX connects ws to the port's TX word select; master PDM RX connects clk to its RX word select. */
static esp_err_t i2s_channel_init_std_mode(i2s_chan_handle_t h, const i2s_std_config_t *cfg)
{
    assert(h->tx);
    esp_rom_gpio_connect_out_signal(cfg->gpio_cfg.ws, h->port ? I2S1O_WS_OUT_IDX : I2S0O_WS_OUT_IDX, false, false);
    return ESP_OK;
}
static esp_err_t i2s_channel_init_pdm_rx_mode(i2s_chan_handle_t h, const i2s_pdm_rx_config_t *cfg)
{
    assert(!h->tx && h->port == I2S_NUM_0);   /* only I2S0 does PDM */
    esp_rom_gpio_connect_out_signal(cfg->gpio_cfg.clk, I2S0I_WS_OUT_IDX, false, false);
    return ESP_OK;
}
static esp_err_t i2s_channel_enable(i2s_chan_handle_t h)
{
    if (h->enabled) return ESP_ERR_INVALID_STATE;
    h->enabled = true;
    h->t0_us = h->audio_end_us = now_us;   /* the queue starts empty: every buffer is DMA's */
    h->cursor = 0;
    return ESP_OK;
}
/* Speaker audio still queued when the channel stops never plays. */
static int64_t cut_us;
static esp_err_t i2s_channel_disable(i2s_chan_handle_t h)
{
    if (!h->enabled) return ESP_ERR_INVALID_STATE;
    if (h->tx && h->audio_end_us > now_us) cut_us += h->audio_end_us - now_us;
    h->enabled = false;
    return ESP_OK;
}
/* Copies into the DMA ring and returns; the ring plays at 16 kHz stereo from the end of what's queued.
 * Audio reaches the amp only while GPIO43 carries the speaker's word select. */
static int64_t heard_us, unheard_us;
static esp_err_t i2s_channel_write(i2s_chan_handle_t h, const void *buf, size_t size, size_t *wrote, int ticks)
{
    (void)buf; (void)ticks;
    if (!h->enabled) return ESP_ERR_INVALID_STATE;
    long frames = (long)(size / 4), first = h->cursor, last = h->cursor + frames - 1;
    for (long d = first / DESC_FRAMES; d <= last / DESC_FRAMES; ++d) {
        int64_t sent = h->t0_us + DESC_US * (d + 1);   /* buffer d's last contents finish */
        if (now_us < sent) now_us = sent; else h->t0_us += now_us - sent;   /* wait for it, or it was free already */
    }
    h->cursor += frames;
    int64_t end = h->t0_us + DESC_US * (last / DESC_FRAMES + RING_DESCS) + (int64_t)(last % DESC_FRAMES + 1) * 1000000 / 16000;
    if (end > h->audio_end_us) h->audio_end_us = end;
    int64_t dur = (int64_t)frames * 1000000 / 16000;
    if (pin_signal[43] == I2S1O_WS_OUT_IDX) heard_us += dur; else unheard_us += dur;
    *wrote = size;
    return ESP_OK;
}
/* The mic answers only while its clock reaches it on GPIO43. */
static int reads_with_clock, reads_without_clock;
static esp_err_t i2s_channel_read(i2s_chan_handle_t h, void *buf, size_t size, size_t *got, int ticks)
{
    (void)ticks;
    if (!h->enabled) return ESP_ERR_INVALID_STATE;
    memset(buf, 0, size);
    *got = size;
    now_us += (int64_t)(size / 2) * 1000000 / 16000;   /* mono frames arrive in real time */
    if (pin_signal[43] == I2S0I_WS_OUT_IDX) ++reads_with_clock; else ++reads_without_clock;
    return ESP_OK;
}

/* esp_codec_dev: only what audio_init() builds; the tests call the speaker's data interface as esp_codec_dev does. */
typedef enum { ESP_CODEC_DEV_TYPE_OUT = 2 } esp_codec_dev_type_t;
enum { ESP_CODEC_DEV_OK = 0, ESP_CODEC_DEV_WRITE_FAIL = -8 };
typedef struct audio_codec_data_if_t audio_codec_data_if_t;
struct audio_codec_data_if_t {
    int (*enable)(const audio_codec_data_if_t *h, esp_codec_dev_type_t type, bool on);
    int (*write)(const audio_codec_data_if_t *h, uint8_t *data, int size);
};
typedef struct { int dev_type; const void *codec_if; const audio_codec_data_if_t *data_if; } esp_codec_dev_cfg_t;
typedef int *esp_codec_dev_handle_t;
static int the_codec;
static const audio_codec_data_if_t *spk_data;
static esp_codec_dev_handle_t esp_codec_dev_new(esp_codec_dev_cfg_t *c) { spk_data = c->data_if; return &the_codec; }
#define MUSE_AUDIO_RATE 16000
'''

# Press-order fakes (muse_press_order.h), matching muse_input.c's per-key seen-up tracking.
PRESS_ORDER_FAKES = r'''
static uint32_t prompt_seq;
static bool press_seen;
static uint32_t press_seen_seq;
static uint32_t seen_talk = UINT32_MAX, seen_enter = UINT32_MAX, seen_escape = UINT32_MAX;
static void reset_seen(void) { press_seen = false; seen_talk = seen_enter = seen_escape = UINT32_MAX; }
static uint32_t muse_link_prompt_seq(void) { return prompt_seq; }
static void muse_input_press_seen_up(uint32_t seq) {
    if (!press_seen || (int32_t)(seq - press_seen_seq) < 0) press_seen_seq = seq;
    press_seen = true;
}
static unsigned muse_input_press_seen_for(unsigned events) {
    if (press_seen) {
        if (events & MUSE_BTN_TALK_PRESS) seen_talk = press_seen_seq;
        if (events & MUSE_BTN_ENTER) seen_enter = press_seen_seq;
        if (events & MUSE_BTN_ESCAPE) seen_escape = press_seen_seq;
    }
    press_seen = false;
    return events;
}
static unsigned muse_gpio_button_poll(muse_gpio_button_t *b) {
    unsigned e = go_next;
    go_next = 0;
    if (e & MUSE_BTN_TALK_PRESS) muse_input_press_seen_up(b->up_seq);
    return e;
}
'''

TESTS = r'''
static i2s_chan_handle_t speaker(void) { return s_tx; }
static i2s_chan_handle_t mic(void) { return s_mic_rx; }
static void set_key(int y, int x, bool down) { key_down[y][x] = down; }
/* Two polls make a key state (the board's debounce). */
static unsigned press(int y, int x, bool down) { set_key(y, x, down); unsigned ev = poll_buttons(); return ev | poll_buttons(); }

static void start(void)
{
    esp_codec_dev_handle_t spk, mc;
    assert(audio_init(&spk, &mc) == ESP_OK);
    assert(spk && !mc && spk_data);
    assert(spk_data->enable(spk_data, ESP_CODEC_DEV_TYPE_OUT, true) == ESP_CODEC_DEV_OK);   /* esp_codec_dev_open */
}
static int16_t pcm[320];
static int read_mic(void) { return mic_read(pcm, 320); }   /* one 20 ms chunk, as muse_audio reads */
static int play(int ms)   /* ms of stereo 16 kHz, in muse_audio's 20 ms pieces */
{
    static uint8_t buf[320 * 4];
    for (int done = 0; done < ms; done += 20) {
        int n = ms - done < 20 ? ms - done : 20;
        int rc = spk_data->write(spk_data, buf, 16 * 4 * n);
        if (rc != ESP_CODEC_DEV_OK) return rc;
    }
    return ESP_CODEC_DEV_OK;
}

/* A sound plays on the speaker, then the next mic read waits for it before taking GPIO43: nothing is cut. */
static void sound_then_mic(void)
{
    start();
    assert(read_mic() == ESP_OK);                 /* awake: the voice task reads the mic */
    assert(play(90) == ESP_CODEC_DEV_OK);         /* a volume chirp, one DMA ring long */
    assert(speaker()->enabled && !mic()->enabled && pin_signal[43] == I2S1O_WS_OUT_IDX);
    assert(read_mic() == ESP_OK);                 /* the idle loop reads again at once */
    assert(heard_us == 90000 && unheard_us == 0 && cut_us == 0);
    assert(mic()->enabled && !speaker()->enabled && pin_signal[43] == I2S0I_WS_OUT_IDX);
    assert(reads_without_clock == 0);
}

/* Back-to-back reads keep the mic on: no restart between chunks (pre-roll, a note, its tail after release). */
static void mic_stays_on(void)
{
    start();
    for (int i = 0; i < 20; ++i) assert(read_mic() == ESP_OK);
    assert(reads_with_clock == 20 && reads_without_clock == 0);
    assert(mic()->enabled && !speaker()->enabled);
}

/* Talk keys never touch audio: releasing Space mid-note leaves the mic recording, and a key before audio starts is fine. */
static void keys_leave_audio_alone(void)
{
    assert(press(3, 13, true) == MUSE_BTN_TALK_PRESS);   /* before audio_init() */
    assert(press(3, 13, false) == MUSE_BTN_TALK_RELEASE);
    start();
    assert(read_mic() == ESP_OK);
    assert(press(3, 13, true) == MUSE_BTN_TALK_PRESS);
    assert(press(3, 13, false) == MUSE_BTN_TALK_RELEASE);
    assert(mic()->enabled && pin_signal[43] == I2S0I_WS_OUT_IDX);
    assert(read_mic() == ESP_OK && reads_without_clock == 0);
}

/* A sound written right after a note (the send chirp) gets GPIO43 and plays. */
static void chirp_after_note(void)
{
    start();
    for (int i = 0; i < 5; ++i) assert(read_mic() == ESP_OK);
    assert(play(90) == ESP_CODEC_DEV_OK);
    assert(heard_us == 90000 && unheard_us == 0);
    assert(!mic()->enabled);
}

/* Closing the speaker to rest stops it; opening again does nothing until a sound is written. */
static void rest_and_wake(void)
{
    start();
    assert(play(20) == ESP_CODEC_DEV_OK);
    vTaskDelay(pdMS_TO_TICKS(30));
    assert(spk_data->enable(spk_data, ESP_CODEC_DEV_TYPE_OUT, false) == ESP_CODEC_DEV_OK);   /* close to rest */
    assert(!speaker()->enabled && !mic()->enabled);
    assert(spk_data->enable(spk_data, ESP_CODEC_DEV_TYPE_OUT, true) == ESP_CODEC_DEV_OK);
    assert(!speaker()->enabled);
    assert(play(20) == ESP_CODEC_DEV_OK && speaker()->enabled && pin_signal[43] == I2S1O_WS_OUT_IDX);
    assert(unheard_us == 0 && cut_us == 0);
}

/* Closing to rest after a mic read stops the mic too: nothing clocks GPIO43 while audio rests. */
static void rest_after_mic(void)
{
    start();
    assert(read_mic() == ESP_OK && mic()->enabled);
    assert(spk_data->enable(spk_data, ESP_CODEC_DEV_TYPE_OUT, false) == ESP_CODEC_DEV_OK);
    assert(!mic()->enabled && !speaker()->enabled);
    assert(read_mic() == ESP_OK && mic()->enabled);   /* the next read starts it again */
}

/* A mic read before audio_init() fails rather than touching a missing lock. */
static void read_before_audio(void)
{
    assert(read_mic() == ESP_FAIL);
}

/* Each menu legend gives its button once, on its press, with Fn held or not. */
static void menu_keys(void)
{
    const struct { int y, x; unsigned bit; } keys[] = {
        { 0, 0, MUSE_BTN_ESCAPE },   /* ` */
        { 2, 11, MUSE_BTN_UP },      /* ; */
        { 3, 11, MUSE_BTN_DOWN },    /* . */
        { 3, 10, MUSE_BTN_LEFT },    /* , */
        { 3, 12, MUSE_BTN_RIGHT },   /* / */
        { 2, 13, MUSE_BTN_ENTER },
    };
    for (int fn = 0; fn < 2; ++fn) {
        set_key(2, 0, fn);   /* Fn */
        poll_buttons(); poll_buttons();
        for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
            assert(press(keys[i].y, keys[i].x, true) == keys[i].bit);
            assert(poll_buttons() == 0);
            assert(press(keys[i].y, keys[i].x, false) == 0);
        }
    }
    assert(press(1, 1, true) == 0);   /* q: no action */
}

/* A key's press is reported on its own debounce: q bouncing beside a held Enter doesn't postpone it. */
static void per_key_debounce(void)
{
    set_key(2, 13, true);   /* Enter down and held */
    unsigned ev = 0;
    for (int i = 0; i < 2; ++i) {
        set_key(1, 1, i & 1);   /* q bouncing every poll */
        ev |= poll_buttons();
    }
    assert(ev == MUSE_BTN_ENTER);
    for (int i = 0; i < 40; ++i) {   /* 400 ms more of q bouncing: no second Enter */
        set_key(1, 1, i & 1);
        assert(poll_buttons() == 0);
    }
}

/* The turn is the key that took it last: pressing the other hands talk over in one poll so a hold never hides a
 * fresh press, and releasing the key that holds the turn ends it while releasing the other ends nothing. */
static void go_and_space(void)
{
    s_talk.pressed = true; go_next = MUSE_BTN_TALK_PRESS;
    assert(poll_buttons() == MUSE_BTN_TALK_PRESS);
    assert(press(3, 13, true) == (MUSE_BTN_TALK_RELEASE | MUSE_BTN_TALK_PRESS));   /* Space takes the turn */
    s_talk.pressed = false; go_next = MUSE_BTN_TALK_RELEASE;
    assert(poll_buttons() == 0);   /* Space still holds the turn */
    assert(press(3, 13, false) == MUSE_BTN_TALK_RELEASE);

    /* Reverse: Space holds, GO takes over, Space releases (no end), GO releases (ends). */
    assert(press(3, 13, true) == MUSE_BTN_TALK_PRESS);
    s_talk.pressed = true; go_next = MUSE_BTN_TALK_PRESS;
    assert(poll_buttons() == (MUSE_BTN_TALK_RELEASE | MUSE_BTN_TALK_PRESS));
    assert(press(3, 13, false) == 0);   /* GO still holds the turn */
    s_talk.pressed = false; go_next = MUSE_BTN_TALK_RELEASE;
    assert(poll_buttons() == MUSE_BTN_TALK_RELEASE);
}

/* Each key (Enter, Escape, Space) counts from its own last sample read up with its debounced state up: a key already
 * down on its first sample before a new showing, or bouncing up for one poll while held, keeps its older showing;
 * once debounced up under the new showing, its next press counts from it. */
static void debounced_up_evidence(void)
{
    prompt_seq = 3;
    assert(poll_buttons() == 0);   /* every key debounced up under 3 */

    /* Enter goes down under 3 (1st sample) and settles under 4 (2nd sample): seen up at 3, not 4. */
    set_key(2, 13, true);
    assert(poll_buttons() == 0);
    prompt_seq = 4;
    reset_seen();
    assert(poll_buttons() == MUSE_BTN_ENTER && seen_enter == 3);

    /* A 1-poll bounce up under 4 while held is no release and gives no up evidence at 4. */
    set_key(2, 13, false);
    assert(poll_buttons() == 0);
    set_key(2, 13, true);
    assert(poll_buttons() == 0);

    /* Debounced release under 4 (2 polls up) updates up_seq to 4; next press reports 4. */
    assert(press(2, 13, false) == 0);
    reset_seen();
    assert(press(2, 13, true) == MUSE_BTN_ENTER && seen_enter == 4);
    assert(press(2, 13, false) == 0);

    /* Same for Escape and Space: first sample under 4, second under 5 -> reports 4. */
    set_key(0, 0, true);
    set_key(3, 13, true);
    assert(poll_buttons() == 0);
    prompt_seq = 5;
    reset_seen();
    assert(poll_buttons() == (MUSE_BTN_ESCAPE | MUSE_BTN_TALK_PRESS));
    assert(seen_escape == 4 && seen_talk == 4);
    assert(press(0, 0, false) == 0);
    assert(press(3, 13, false) == MUSE_BTN_TALK_RELEASE);
}

/* Keys from both sources (the matrix and GO) settling in one poll keep each key's own seen-up evidence: a stale press
 * on one source never taints a fresh press on the other. */
static void keys_in_one_poll_keep_own_evidence(void)
{
    prompt_seq = 3;
    assert(poll_buttons() == 0);   /* Enter, Escape, Space all debounced up under 3 */
    set_key(2, 13, true);          /* Enter sample 1 under 3 (up_seq stays 3) */
    assert(poll_buttons() == 0);
    prompt_seq = 4;
    s_talk.pressed = true; s_talk.up_seq = 4; go_next = MUSE_BTN_TALK_PRESS;   /* GO fresh under 4 */
    reset_seen();
    assert(poll_buttons() == (MUSE_BTN_ENTER | MUSE_BTN_TALK_PRESS));
    assert(seen_enter == 3 && seen_talk == 4);   /* stale Enter never taints fresh GO */
    s_talk.pressed = false; go_next = MUSE_BTN_TALK_RELEASE;
    assert(poll_buttons() == MUSE_BTN_TALK_RELEASE);
    assert(press(2, 13, false) == 0);

    /* Reverse: fresh Enter (up under 4) alongside stale GO (up under 3). */
    prompt_seq = 4;
    assert(poll_buttons() == 0);   /* Enter debounced up under 4 */
    set_key(2, 13, true);
    assert(poll_buttons() == 0);
    s_talk.pressed = true; s_talk.up_seq = 3; go_next = MUSE_BTN_TALK_PRESS;
    reset_seen();
    assert(poll_buttons() == (MUSE_BTN_ENTER | MUSE_BTN_TALK_PRESS));
    assert(seen_enter == 4 && seen_talk == 3);   /* stale GO never taints fresh Enter */
    s_talk.pressed = false; go_next = MUSE_BTN_TALK_RELEASE;
    assert(poll_buttons() == MUSE_BTN_TALK_RELEASE);
    assert(press(2, 13, false) == 0);
}

/* Space and GO both pressing in one poll: Space reports now with its own evidence; GO waits for the next poll and
 * reports then with s_talk.up_seq (unless released meanwhile). */
static void go_and_space_in_one_poll(void)
{
    prompt_seq = 4;
    assert(poll_buttons() == 0);   /* Space debounced up under 4 */
    set_key(3, 13, true);          /* Space sample 1 under 4 (up_seq stays 4) */
    assert(poll_buttons() == 0);

    /* Sample 2 of Space (up_seq=4) and GO press (up_seq=3) arrive in the same poll. */
    s_talk.pressed = true; s_talk.up_seq = 3; go_next = MUSE_BTN_TALK_PRESS;
    reset_seen();
    assert(poll_buttons() == MUSE_BTN_TALK_PRESS);
    assert(seen_talk == 4);   /* Space's press, Space's evidence */

    /* Next poll: deferred GO press fires, handing talk over with GO's own up_seq=3. */
    reset_seen();
    assert(poll_buttons() == (MUSE_BTN_TALK_RELEASE | MUSE_BTN_TALK_PRESS));
    assert(seen_talk == 3);

    /* Release both cleanly. */
    s_talk.pressed = false; go_next = MUSE_BTN_TALK_RELEASE;
    assert(poll_buttons() == MUSE_BTN_TALK_RELEASE);
    assert(press(3, 13, false) == 0);

    /* Deferred GO press cancelled if GO releases before the next poll. */
    prompt_seq = 5;
    assert(poll_buttons() == 0);
    set_key(3, 13, true);
    assert(poll_buttons() == 0);
    s_talk.pressed = true; s_talk.up_seq = 5; go_next = MUSE_BTN_TALK_PRESS;
    reset_seen();
    assert(poll_buttons() == MUSE_BTN_TALK_PRESS && seen_talk == 5);
    s_talk.pressed = false; go_next = MUSE_BTN_TALK_RELEASE;
    reset_seen();
    assert(poll_buttons() == 0 && seen_talk == UINT32_MAX);   /* GO released before firing: Space keeps the turn */
    assert(press(3, 13, false) == MUSE_BTN_TALK_RELEASE);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    switch (atoi(argv[1])) {
    case 0: sound_then_mic(); break;
    case 1: mic_stays_on(); break;
    case 2: keys_leave_audio_alone(); break;
    case 3: chirp_after_note(); break;
    case 4: rest_and_wake(); break;
    case 5: read_before_audio(); break;
    case 6: menu_keys(); break;
    case 7: go_and_space(); break;
    case 8: rest_after_mic(); break;
    case 9: per_key_debounce(); break;
    case 10: debounced_up_evidence(); break;
    case 11: keys_in_one_poll_keep_own_evidence(); break;
    case 12: go_and_space_in_one_poll(); break;
    default: return 2;
    }
    return 0;
}
'''


class CardputerV11(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        header = (ROOT / 'components/muse/muse_board.h').read_text()
        buttons = '\n'.join(re.findall(r'^#define MUSE_BTN_.*', header, re.M))
        source = FAKES + buttons + '\n' + PRESS_ORDER_FAKES + board_core() + TESTS
        c = Path(cls.tmp.name) / 'cardputer_v11.c'
        c.write_text(source)
        cls.binary = c.with_suffix('')
        subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-Wno-unused-function', '-Wno-unused-variable', '-Wno-unused-const-variable',
                        *sanitizer_flags(), str(c), '-o', str(cls.binary)],
                       check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_case(self, n):
        ran = subprocess.run([str(self.binary), str(n)], capture_output=True, text=True)
        self.assertEqual(ran.returncode, 0, ran.stderr)

    def test_a_sound_plays_out_before_the_mic_takes_gpio43(self):
        self.run_case(0)

    def test_back_to_back_mic_reads_keep_the_mic_on(self):
        self.run_case(1)

    def test_talk_keys_never_touch_audio(self):
        self.run_case(2)

    def test_the_send_chirp_gets_gpio43(self):
        self.run_case(3)

    def test_a_resting_speaker_stays_off_until_a_sound(self):
        self.run_case(4)

    def test_a_mic_read_before_audio_starts_fails(self):
        self.run_case(5)

    def test_menu_keys_with_and_without_fn(self):
        self.run_case(6)

    def test_go_and_space_hand_over_the_talk_turn(self):
        self.run_case(7)

    def test_rest_after_a_mic_read_stops_the_mic(self):
        self.run_case(8)

    def test_a_held_key_is_reported_on_its_own_debounce(self):
        self.run_case(9)

    def test_each_key_counts_from_its_last_debounced_up_sample(self):
        self.run_case(10)

    def test_keys_in_one_poll_keep_their_own_seen_up_evidence(self):
        self.run_case(11)

    def test_go_and_space_in_one_poll_each_keep_their_own_evidence(self):
        self.run_case(12)

    def test_display_registers_draw_fault_callback(self):
        src = BOARD.read_text()
        self.assertIn('#include "muse_adapter_draw.h"', src)
        start = src[src.index('static lv_display_t *display_start('):src.index('static bool display_lock(')]
        self.assertIn('muse_adapter_draw_bitmap', start)
        self.assertLess(start.index('esp_lv_adapter_set_draw_bitmap_callbacks('),
                        start.index('esp_lv_adapter_start()'))

if __name__ == '__main__':
    unittest.main()
