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

"""Stack-Chan's servo writer, stall handling, motion task, power-offs and
Muse's head moves and light, from board_m5stack_stackchan.c (with
boards/stackchan_moves.c), compiled on the host against a fake servo bus and
LED expander.

The motion task runs on its own thread, one loop at a time: each of its
vTaskDelay()s hands control back to the test, which lets it take the next
loop. The fake bus records every servo frame and LED write, and which thread
sent it."""

import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
BOARD = ROOT / "components/muse/boards/board_m5stack_stackchan.c"
BOARDS = ROOT / "components/muse/boards"
POLICY = ROOT / "components/muse/muse_battery_policy.h"


def function(source: str, name: str) -> str:
    match = re.search(r"^(?:static )?[A-Za-z_][\w \*]*?\b" + name + r"\([^;{]*\)\s*\{", source, re.M)
    if not match:
        raise AssertionError(f"{name} not found in {BOARD.name}")
    pos, depth = match.end(), 1
    while depth:
        depth += (source[pos] == "{") - (source[pos] == "}")
        pos += 1
    return source[match.start():pos]


HEADER = r"""
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_TIMEOUT 0x107
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
/* The logs check their arguments against the format, and print nothing. */
#define ESP_LOGI(tag, ...) do { (void)(tag); if (0) printf(__VA_ARGS__); } while (0)
#define ESP_LOGW(tag, ...) do { (void)(tag); if (0) printf(__VA_ARGS__); } while (0)
#define ESP_LOGE(tag, ...) ((void)(tag))
#define ESP_LOGD(tag, ...) ((void)(tag))
#define ESP_RETURN_ON_FALSE(c, e, tag, ...) do { if (!(c)) return (e); } while (0)
#define ESP_RETURN_ON_ERROR(x, tag, ...) do { esp_err_t err_ = (x); if (err_ != ESP_OK) return err_; } while (0)
typedef int uart_port_t;
#define UART_NUM_1 1
typedef int gpio_num_t;
#define GPIO_NUM_6 6
#define GPIO_NUM_7 7
typedef unsigned TickType_t;
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define pdTRUE 1
#define portMAX_DELAY 0xffffffffu
typedef void *TaskHandle_t;
typedef void *esp_codec_dev_handle_t;
typedef void *i2c_master_dev_handle_t;
typedef enum { MUSE_MODE_BOOT, MUSE_MODE_IDLE, MUSE_MODE_LISTENING, MUSE_MODE_THINKING,
               MUSE_MODE_SPEAKING, MUSE_MODE_OFF } muse_mode_t;
typedef struct { bool usb; int battery_pct, battery_mv; } muse_power_t;

/* The clock: real time, or (g_fake) only what waits and a case's own steps move it by. */
static bool g_fake;
static int64_t g_now;
static int64_t g_fixed_us = -1;   /* the clock held there (a pattern's phase); -1: real time */
static int64_t esp_timer_get_time(void) {
    if (g_fake) return g_now;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return g_fixed_us >= 0 ? g_fixed_us : (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* What the board sees. */
static muse_mode_t g_mode = MUSE_MODE_IDLE;
static bool g_asleep, g_usb = true;
static int g_pct = 80, g_mv = 4000;   /* the latest reading's percentage (-1: none) and millivolts (0: none) */
static muse_mode_t muse_state_mode(float *secs) { if (secs) *secs = 0; return g_mode; }
static float muse_state_level(void) { return 0.5f; }
static muse_power_t muse_state_power(void) { return (muse_power_t){ .usb = g_usb, .battery_pct = g_pct, .battery_mv = g_mv }; }
/* g_asleep_hook: runs once, at the next read of the screen's state (a command arriving just then). */
static void (*g_asleep_hook)(void);
static bool muse_state_asleep(void) {
    bool asleep = g_asleep;
    void (*hook)(void) = g_asleep_hook;
    g_asleep_hook = NULL;
    if (hook) hook();
    return asleep;
}
static void muse_state_set_asleep(bool asleep) { g_asleep = asleep; }
static bool g_ring;   /* the mic ring: on from a talk press */
static bool muse_mic_ring_on(void) { return g_ring; }
static const char *esp_err_to_name(esp_err_t err) { (void)err; return "error"; }
/* Muse's plans, under the board's lock (a mutex here). */
typedef pthread_mutex_t portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED PTHREAD_MUTEX_INITIALIZER
#define taskENTER_CRITICAL(m) pthread_mutex_lock(m)
#define taskEXIT_CRITICAL(m) pthread_mutex_unlock(m)
#include "stackchan_commands.h"
#include "stackchan_moves.h"

/* The bus: every servo frame and LED write, and whether the motion task sent it. */
enum { TORQUE, GOAL, READ, LED };
typedef struct { int kind, id, value; bool from_task; } write_t;
static write_t g_writes[100000];
static int g_nwrites;
static pthread_t g_task_thread;
static bool g_task_started, g_parked, g_preempt;
/* Counting semaphores from a mutex and a condition (macOS has no unnamed POSIX ones). */
typedef struct { pthread_mutex_t m; pthread_cond_t c; int n; } sem_t;
static sem_t g_go = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0 },
             g_done = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0 },
             g_notify = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0 };
static void sem_post(sem_t *s) { pthread_mutex_lock(&s->m); s->n++; pthread_cond_signal(&s->c); pthread_mutex_unlock(&s->m); }
static void sem_wait(sem_t *s) {
    pthread_mutex_lock(&s->m);
    while (!s->n) pthread_cond_wait(&s->c, &s->m);
    s->n--;
    pthread_mutex_unlock(&s->m);
}
static void record(int kind, int id, int value) {
    assert(g_nwrites < (int)(sizeof(g_writes) / sizeof(g_writes[0])));
    bool from_task = g_task_started && pthread_equal(pthread_self(), g_task_thread);
    g_writes[g_nwrites++] = (write_t){ kind, id, value, from_task };
    /* The motion task runs beside the caller: unless it's parked, it may take
     * a loop between any two of the caller's writes. */
    if (g_preempt && g_task_started && !from_task && !g_parked) {
        sem_post(&g_go);
        sem_wait(&g_done);
    }
}
static int g_read_id;   /* the servo the last read asked */
static int uart_write_bytes(uart_port_t port, const char *src, size_t len) {
    (void)port;
    const uint8_t *b = (const uint8_t *)src;
    assert(len >= 8 && b[0] == 0xFF && b[1] == 0xFF);
    if (b[4] == 0x03 && b[5] == 40) record(TORQUE, b[2], b[6]);
    else if (b[4] == 0x03 && b[5] == 42) record(GOAL, b[2], (b[6] << 8) | b[7]);
    else if (b[4] == 0x02) { record(READ, b[2], 0); g_read_id = b[2]; }
    else assert(!"unknown servo frame");
    return (int)len;
}
/* The pitch servo's feedback: position, load and current; the yaw's position (g_fb_yaw, -1: it doesn't answer). */
static int g_fb_pos = 690, g_fb_load, g_fb_current, g_fb_yaw = -1;
static bool g_fb_ok = true;
static int uart_flush_input(uart_port_t port) { (void)port; return 0; }
static int uart_wait_tx_done(uart_port_t port, TickType_t t) { (void)port; (void)t; return 0; }
/* g_read_hook: runs once, at the next servo read (something arriving while the servos are asked), or past
 * g_read_skip more reads. */
static void (*g_read_hook)(void);
static int g_read_skip;
static int uart_read_bytes(uart_port_t port, void *buf, uint32_t len, TickType_t t) {
    (void)port;
    void (*hook)(void) = g_read_skip > 0 ? NULL : g_read_hook;
    if (g_read_hook && g_read_skip > 0) g_read_skip--;
    else g_read_hook = NULL;
    if (hook) hook();
    if (!g_fb_ok || (g_read_id == 1 && g_fb_yaw < 0)) {
        if (g_fake) g_now += (int64_t)t * 1000;   /* no answer: the read's wait goes by */
        return 0;
    }
    int pos = g_read_id == 1 ? g_fb_yaw : g_fb_pos;
    uint8_t f[21] = { 0xFF, 0xFF, (uint8_t)g_read_id, 17, 0 };
    uint8_t *m = f + 5;
    m[0] = (uint8_t)(pos >> 8); m[1] = (uint8_t)pos;
    m[4] = (uint8_t)(g_fb_load >> 8); m[5] = (uint8_t)g_fb_load;
    m[13] = (uint8_t)(g_fb_current >> 8); m[14] = (uint8_t)g_fb_current;
    uint8_t sum = 0;
    for (int k = 2; k < 20; k++) sum += f[k];
    f[20] = (uint8_t)~sum;
    assert(len >= sizeof(f));
    memcpy(buf, f, sizeof(f));
    return sizeof(f);
}
/* The LED refreshes (each shows what the LED RAM holds), counted apart from g_writes, where the cases count servo
 * frames and LED RAM writes: how many, and g_nwrites at the latest one (more than i if it came after write i). */
static int g_refreshes, g_refresh_at = -1;
static int g_refresh_refuse;   /* LED refreshes the expander refuses (shown nothing) */
static void (*g_led_hook)(void);   /* runs once, at the next LED RAM write */
static esp_err_t i2c_master_transmit(i2c_master_dev_handle_t dev, const uint8_t *buf, size_t len, int timeout) {
    (void)dev; (void)len; (void)timeout;
    if (buf[0] == 0x30 && g_led_hook) {
        void (*hook)(void) = g_led_hook;
        g_led_hook = NULL;
        hook();
    }
    if (buf[0] == 0x30) record(LED, 0, buf[1] | buf[2] << 8);   /* the LED RAM: the first LED's RGB565 */
    else if (buf[0] == 0x24 && (buf[1] & 0x40)) {
        if (g_refresh_refuse > 0) { g_refresh_refuse--; return ESP_FAIL; }
        g_refreshes++; g_refresh_at = g_nwrites;
    }
    return ESP_OK;
}

/* Scheduling: the motion task and the test take turns, one loop at a time.
 * g_hung: no motion task thread (a case playing its part): a wait only moves
 * the fake clock (by g_jump_us once, if set), and a park runs g_on_park. */
static bool g_hung;
static int64_t g_jump_us;
static void (*g_on_park)(void);
static void vTaskDelay(TickType_t ticks) {
    if (g_fake) {
        g_now += g_jump_us ? g_jump_us : (int64_t)ticks * 1000;
        g_jump_us = 0;
    }
    if (g_hung) {
        return;
    }
    if (g_task_started && pthread_equal(pthread_self(), g_task_thread)) {
        sem_post(&g_done);
        sem_wait(&g_go);
    } else {
        sem_post(&g_go);   /* the test waiting (power_off's wait): the task takes a loop */
        sem_wait(&g_done);
    }
}
static unsigned ulTaskNotifyTake(int clear, TickType_t wait) {
    (void)clear; (void)wait;
    if (g_hung) { assert(g_on_park); g_on_park(); return 1; }
    g_parked = true;
    sem_post(&g_done);   /* parked: the test goes on */
    sem_wait(&g_notify);
    g_parked = false;
    return 1;
}
static void xTaskNotifyGive(TaskHandle_t task) {
    (void)task;
    if (g_hung) return;
    sem_post(&g_notify);
    sem_wait(&g_done);   /* until the task's next delay */
}

/* The power-offs' own steps: the display and codecs taken down (g_teardown), the PMU's cut. */
static esp_err_t g_pmu_off_result = ESP_FAIL;
static int g_writes_at_pmu_off = -1, g_teardown, g_below_pct;
static esp_err_t bsp_display_backlight_off(void) { ++g_teardown; return ESP_OK; }
static bool bsp_display_lock(int ms) { (void)ms; return true; }
static void bsp_display_unlock(void) {}
static esp_err_t lvgl_port_stop(void) { ++g_teardown; return ESP_OK; }
static int esp_codec_dev_close(esp_codec_dev_handle_t dev) { (void)dev; ++g_teardown; return 0; }
static esp_err_t muse_pmu_power_off(void) { g_writes_at_pmu_off = g_nwrites; return g_pmu_off_result; }
/* The low-battery cut: refused, as the AXP2101 does once VBUS is back. */
static esp_err_t muse_pmu_power_off_if_battery_below(int pct) {
    g_below_pct = pct;
    g_writes_at_pmu_off = g_nwrites;
    return ESP_ERR_INVALID_STATE;
}
"""

CASES = r"""
static void *task_main(void *arg) { stackchan_motion_task(arg); return NULL; }
static void start(void) {
    s_servos_ready = true;
    s_body_5v = true;
    s_py32_dev = (i2c_master_dev_handle_t)1;
    s_pmu = true;
    s_motion_task = (TaskHandle_t)1;
    g_task_started = true;
    assert(pthread_create(&g_task_thread, NULL, task_main, NULL) == 0);
    sem_wait(&g_done);   /* at its start-up delay */
    sem_post(&g_go); sem_wait(&g_done);   /* centred, at its first loop's delay */
}
static void loops(int n) { for (int i = 0; i < n; i++) { sem_post(&g_go); sem_wait(&g_done); } }
static int count(int from, int kind) {
    int n = 0;
    for (int i = from; i < g_nwrites; i++) n += g_writes[i].kind == kind;
    return n;
}
/* Writes of `kind` from `from` to servo `id` (the LEDs: 0) with `value` (the LEDs: the first LED's RGB565). */
static int count_of(int from, int kind, int id, int value) {
    int n = 0;
    for (int i = from; i < g_nwrites; i++) {
        n += g_writes[i].kind == kind && g_writes[i].id == id && g_writes[i].value == value;
    }
    return n;
}

/* Each servo's goal stays inside its fixed window, whatever asked for it. */
static void writer_limits(void) {
    s_servos_ready = true;
    scs_write_pos(SERVO_ID_PITCH, 950, 0, 0);
    scs_write_pos(SERVO_ID_PITCH, 500, 0, 0);
    scs_write_pos(SERVO_ID_PITCH, 700, 0, 0);
    scs_write_pos(SERVO_ID_YAW, 1000, 0, 0);
    scs_write_pos(SERVO_ID_YAW, 0, 0, 0);
    int want[][2] = { { SERVO_ID_PITCH, PITCH_MAX }, { SERVO_ID_PITCH, PITCH_MIN }, { SERVO_ID_PITCH, 700 },
                      { SERVO_ID_YAW, YAW_MAX }, { SERVO_ID_YAW, YAW_MIN } };
    assert(g_nwrites == 5);
    for (int i = 0; i < 5; i++) assert(g_writes[i].id == want[i][0] && g_writes[i].value == want[i][1]);
}

/* The head held below the window (moved there with torque off) and blocked
 * on its way up: no limit is taken from there and nothing is held there. */
static void stall_outside_the_window(void) {
    s_servos_ready = true;
    s_py32_dev = (i2c_master_dev_handle_t)1;
    g_fb_pos = 600; g_fb_current = 400; g_fb_load = 700;
    int goal = 690;
    for (int i = 0; i < 6; i++) assert(!pitch_check_stall(&goal) && goal == 690);
    assert(s_pitch_stall.runtime_min == PITCH_MIN && s_pitch_stall.runtime_max == PITCH_MAX);
    assert(count(0, GOAL) == 0);
    /* Inside the window a stall still sets the limit and holds there. */
    g_fb_pos = 700;
    bool stalled = false;
    goal = 760;
    for (int i = 0; i < 6 && !stalled; i++) stalled = pitch_check_stall(&goal);
    assert(stalled && goal == 700 && s_pitch_stall.runtime_max == 700 && s_pitch_stall.runtime_min == PITCH_MIN);
    assert(g_writes[g_nwrites - 1].kind == GOAL && g_writes[g_nwrites - 1].value == 700);
}

/* An idle's settle, from `at` (its first loop) and `shown` (the LED refreshes by then): every goal at its servo's
 * center, on both servos, then torque off on both and the LEDs off (black), once each, as the last three writes,
 * and the black shown once, after its write. */
static void settled(int at, int shown) {
    int n = g_nwrites;
    assert(n - at >= 3);
    for (int i = at; i < n - 3; i++) {
        const write_t *w = &g_writes[i];
        if (w->kind == GOAL) {
            assert(w->value == (w->id == SERVO_ID_YAW ? YAW_CENTER : PITCH_CENTER));
        } else {
            assert(w->kind == READ);   /* the pitch's stall check */
        }
    }
    assert(count_of(at, GOAL, SERVO_ID_YAW, YAW_CENTER) >= 1 && count_of(at, GOAL, SERVO_ID_PITCH, PITCH_CENTER) >= 1);
    assert(count_of(n - 3, TORQUE, SERVO_ID_YAW, 0) == 1 && count_of(n - 3, TORQUE, SERVO_ID_PITCH, 0) == 1 &&
           count_of(n - 3, LED, 0, 0) == 1);
    int black = n - 1;
    while (g_writes[black].kind != LED) black--;
    assert(g_refreshes - shown == 1 && g_refresh_at > black);
}

/* Idle on USB: centred, then torque and LEDs off once settled (~1.4 s), and
 * nothing more on the bus however long it stays idle. A turn takes torque
 * back, and the next idle centres the head and lets go again. */
static void idle_writes_nothing_once_settled(void) {
    start();   /* idle, on USB */
    int at = g_nwrites, shown = g_refreshes;
    loops(40);
    settled(at, shown);
    at = g_nwrites;
    shown = g_refreshes;
    loops(800);   /* 32 s */
    assert(g_nwrites == at && g_refreshes == shown);
    g_mode = MUSE_MODE_LISTENING;
    loops(4);
    assert(count(at, TORQUE) == 2 && count_of(at, TORQUE, SERVO_ID_YAW, 1) == 1 &&
           count_of(at, TORQUE, SERVO_ID_PITCH, 1) == 1 && count(at, GOAL) >= 2);
    g_mode = MUSE_MODE_IDLE;
    at = g_nwrites;
    shown = g_refreshes;
    loops(40);
    settled(at, shown);
}

/* A reply on battery at 15 %: torque let go (by the low-battery guard, if it
 * was on) and the LEDs off. USB plugged in mid-reply lights them again, with
 * torque still off. */
static void lit_with_torque_off(void) {
    g_pct = 15;
    g_usb = false;
    g_mode = MUSE_MODE_SPEAKING;
    loops(4);
    int at = g_nwrites;
    g_usb = true;
    loops(4);
    assert(count(at, LED) == 4 && count_of(at, LED, 0, 0) == 0 && count(at, TORQUE) == 0 && count(at, GOAL) == 0);
}

/* An idle that begins with torque off and the LEDs lit takes no torque back, whatever the latest reading says
 * (USB, or unplugged again as the reply ends): no torque and no goals, so the head stays where it was let go.
 * The settle turns the LEDs off once, and nothing more goes on the bus after that. */
static void idle_after_a_low_battery_release(void) {
    start();
    for (int usb = 1; usb >= 0; usb--) {
        lit_with_torque_off();
        g_usb = usb;
        g_mode = MUSE_MODE_IDLE;
        int at = g_nwrites, shown = g_refreshes;
        loops(40);
        assert(g_nwrites - at == 1 && count_of(at, LED, 0, 0) == 1);
        assert(g_refreshes - shown == 1 && g_refresh_at > at);   /* the black shown, once */
        at = g_nwrites;
        shown = g_refreshes;
        loops(800);   /* 32 s */
        assert(g_nwrites == at && g_refreshes == shown);
    }
}

/* Asleep: torque and LEDs off once, then nothing on the bus; awake again,
 * the head moves. */
static void asleep_writes_nothing(void) {
    start();
    g_mode = MUSE_MODE_LISTENING;
    int at = g_nwrites;
    loops(6);
    assert(count(at, LED) == 6 && count(at, GOAL) >= 3);
    g_asleep = true;
    at = g_nwrites;
    loops(1);
    assert(count(at, TORQUE) == 2 && count(at, LED) == 1 && g_nwrites - at == 3);
    for (int i = at; i < g_nwrites; i++) assert(g_writes[i].value == 0);
    at = g_nwrites;
    g_mode = MUSE_MODE_IDLE;
    loops(800);   /* 32 s */
    assert(g_nwrites == at);
    g_mode = MUSE_MODE_OFF;
    g_asleep = false;
    loops(20);
    assert(g_nwrites == at);
    g_mode = MUSE_MODE_LISTENING;
    loops(4);
    assert(count(at, TORQUE) == 2 && count(at, GOAL) >= 2 && count(at, LED) == 4);
}

/* On battery at 15 %: torque released. A reading with no percentage, the voltage fine, keeps that verdict, so
 * a turn takes no torque back; a reading with one ends it. A low reading taken while the screen is dark counts
 * the same: a wake with no percentage after it takes no torque back either. */
static void low_battery_kept_without_a_percentage(void) {
    g_usb = false;
    g_pct = 15;
    start();
    loops(1);
    int at = g_nwrites;
    g_pct = -1;
    g_mode = MUSE_MODE_LISTENING;
    loops(4);
    assert(count(at, TORQUE) == 0 && count(at, GOAL) == 0);
    g_pct = 50;
    g_mode = MUSE_MODE_THINKING;
    loops(2);
    assert(count(at, TORQUE) == 2 && count(at, GOAL) >= 1);
    g_asleep = true;
    loops(1);   /* torque and LEDs off */
    g_pct = 15;   /* read in the dark */
    loops(2);
    g_pct = -1;
    g_asleep = false;
    at = g_nwrites;
    loops(4);
    assert(count(at, TORQUE) == 0 && count(at, GOAL) == 0);
}

/* The goal last sent to servo `id` before write `before`. */
static int last_goal(int before, int id) {
    for (int i = before - 1; i >= 0; i--) {
        if (g_writes[i].kind == GOAL && g_writes[i].id == id) return g_writes[i].value;
    }
    assert(!"no goal sent");
    return -1;
}

/* A listen of `n` loops from write `at`, held on `yaw` and `pitch`: each servo keeps getting goals, every one of
 * them its held one, with no torque-off, and the LEDs pulse blue on every loop. Returns its torque writes (all
 * torque-on). */
static int held_still(int at, int n, int yaw, int pitch) {
    int yaws = count_of(at, GOAL, SERVO_ID_YAW, yaw), pitches = count_of(at, GOAL, SERVO_ID_PITCH, pitch);
    int leds = 0, first = -1;
    bool pulsing = false;
    assert(yaws >= n / 2 && pitches >= n / 2 && yaws + pitches == count(at, GOAL));
    for (int i = at; i < g_nwrites; i++) {
        const write_t *w = &g_writes[i];
        assert(w->kind != TORQUE || w->value == 1);
        if (w->kind == LED) {
            assert((w->value >> 11) == 0 && (w->value & 0x1F) != 0);   /* RGB565: no red, some blue */
            if (first < 0) first = w->value;
            pulsing |= w->value != first;
            leds++;
        }
    }
    assert(leds == n && pulsing);
    return count(at, TORQUE);
}

/* Listening holds the head still, torque on, on the goals sent last before it: the centre from a settled idle,
 * and from a reply wherever its last sent goal left the head (not the goal its last loop computed and didn't
 * send), for 4 s each. The fake clock moves 40 ms a loop, so a nod or tilt would show in the goals. */
static void listening_holds_still(void) {
    g_fake = true;
    g_now = 1000000;
    start();   /* idle, on USB */
    loops(40);   /* settled: torque off */
    g_mode = MUSE_MODE_LISTENING;
    int at = g_nwrites;
    loops(100);
    assert(held_still(at, 100, YAW_CENTER, PITCH_CENTER) == 2 &&
           count_of(at, TORQUE, SERVO_ID_YAW, 1) == 1 && count_of(at, TORQUE, SERVO_ID_PITCH, 1) == 1);
    g_mode = MUSE_MODE_SPEAKING;
    loops(30);
    do { at = g_nwrites; loops(1); } while (count(at, GOAL));   /* end on a loop whose goal wasn't sent */
    int yaw = last_goal(g_nwrites, SERVO_ID_YAW), pitch = last_goal(g_nwrites, SERVO_ID_PITCH);
    assert(yaw != YAW_CENTER && pitch != PITCH_CENTER);   /* the reply left the head off the centre */
    g_mode = MUSE_MODE_LISTENING;
    at = g_nwrites;
    loops(100);
    assert(held_still(at, 100, yaw, pitch) == 0);   /* torque stays on */
}

/* Two stalls in opposite directions: the head stuck at 706 on its way down to the centre, then, found below that
 * (moved by hand), stuck at 690 on its way back up, and still stuck there. A listen then keeps the second stall's
 * hold, one pitch goal for 4 s: the limits the two stalls left neither clamp it back and forth nor drive it back
 * into what holds the head. */
static void listening_after_opposite_stalls(void) {
    g_fake = true;
    g_now = 1000000;
    start();   /* idle, on USB: torque on while it settles at the centre */
    g_fb_current = 400;   /* a current spike on every read: a stall wherever the head is stuck */
    g_fb_pos = 706;
    loops(6);
    assert(last_goal(g_nwrites, SERVO_ID_PITCH) == 706);   /* held there */
    g_fb_pos = 690;
    loops(6);
    assert(last_goal(g_nwrites, SERVO_ID_PITCH) == 690);
    g_mode = MUSE_MODE_LISTENING;
    int at = g_nwrites;
    loops(100);
    assert(held_still(at, 100, YAW_CENTER, 690) == 0);
}

/* The boot pulse held at its brightest (4t = pi/2), so its colour can't round to black. */
static void boot_pulse_bright(void) { g_fixed_us = 392699; }

/* A boot on a low battery: from the task's start-up colour on, the LEDs stay dark, the boot pulse too, and so do
 * they in idle (whose own dark comes only with its torque release, and a low battery has torque off). */
static void boot_low_battery(void) {
    g_usb = false;
    g_pct = 15;
    g_mode = MUSE_MODE_BOOT;
    boot_pulse_bright();
    int at = g_nwrites;
    start();
    loops(10);
    g_mode = MUSE_MODE_IDLE;
    loops(60);
    for (int i = at; i < g_nwrites; i++) assert(g_writes[i].kind != LED || g_writes[i].value == 0);
    assert(count(at, LED) > 0);
}

/* A low battery in a reply turns the LEDs and torque off; USB comes back mid-reply (its colour again, torque still
 * off); then idle: the LEDs go dark at its settle all the same. */
static void leds_dark_with_torque_off(void) {
    g_usb = false;
    g_pct = 15;
    g_mode = MUSE_MODE_SPEAKING;
    start();
    loops(5);
    g_usb = true;
    loops(5);
    bool lit = false;
    for (int i = 0; i < g_nwrites; i++) lit = g_writes[i].kind == LED ? g_writes[i].value != 0 : lit;
    assert(lit);
    g_mode = MUSE_MODE_IDLE;
    loops(40);
    int last = -1;
    for (int i = 0; i < g_nwrites; i++) if (g_writes[i].kind == LED) last = g_writes[i].value;
    assert(last == 0);
}

/* On battery with nothing read yet, the boot stays dark until a reading says the battery isn't low. */
static void boot_unread_battery(void) {
    g_usb = false;
    g_pct = -1;
    g_mv = 0;
    g_mode = MUSE_MODE_BOOT;
    boot_pulse_bright();
    int at = g_nwrites;
    start();
    loops(10);
    for (int i = at; i < g_nwrites; i++) assert(g_writes[i].kind != LED || g_writes[i].value == 0);
    g_pct = 80;
    g_mv = 4000;
    at = g_nwrites;
    loops(3);
    bool lit = false;
    for (int i = at; i < g_nwrites; i++) lit |= g_writes[i].kind == LED && g_writes[i].value != 0;
    assert(lit);
}

/* A power-off: the motion task stops between writes, the power-off's
 * torque-off and LEDs-off are the last writes; if it fails the task carries on. */
static void off_sequence(esp_err_t (*off)(void), esp_err_t refused) {
    s_spk = s_mic = (esp_codec_dev_handle_t)1;   /* both codecs open */
    start();
    g_mode = MUSE_MODE_SPEAKING;
    loops(4);
    g_preempt = true;
    int at = g_nwrites;
    assert(off() == refused);   /* the PMU refused */
    int resumed = g_writes_at_pmu_off;
    assert(g_writes_at_pmu_off > at);
    bool after_stop = false;
    int ours = 0;
    for (int i = at; i < g_writes_at_pmu_off; i++) {
        if (!g_writes[i].from_task) { after_stop = true; ours++; }
        else assert(!after_stop);   /* nothing from the task once power_off writes */
    }
    assert(ours == 3);   /* torque off twice, the LEDs off */
    assert(g_writes[g_writes_at_pmu_off - 1].kind == LED && g_writes[g_writes_at_pmu_off - 1].value == 0);
    loops(4);
    assert(count(resumed, TORQUE) == 2 && count(resumed, GOAL) >= 2);
    for (int i = resumed; i < g_nwrites; i++) assert(g_writes[i].from_task && (g_writes[i].kind != TORQUE || g_writes[i].value == 1));
}
static void power_off_sequence(void) {
    off_sequence(power_off, ESP_FAIL);
    assert(g_teardown == 4);   /* backlight, LVGL, both codecs */
}
/* The low-battery cut leaves the display and codecs as they are until the
 * PMU's own guarded cut (which refused here: USB came back). */
static void low_battery_sequence(void) {
    off_sequence(power_off_low_battery, ESP_ERR_INVALID_STATE);
    assert(g_teardown == 0 && g_below_pct == BATTERY_OFF_BELOW_PCT + MUSE_BATTERY_SHUTDOWN_HYSTERESIS_PCT);
}
/* The motion task's park (motion_park), with the power-off's side played in
 * its waits: it acknowledges the exact word it parks on, a new request that
 * comes while it's parked (the last one's resume and the next request
 * between two of its wakes) is acknowledged as its own, and once a resume
 * lets it go its acknowledgement is the old word's, which no new request
 * takes for its own. */
static int g_park_step;
static unsigned g_park_seen[4];
static void park_script(void) {
    assert(g_park_step < 4);
    g_park_seen[g_park_step] = atomic_load(&s_motion_ack);
    if (g_park_step++ == 0) {
        motion_resume();
        (void)motion_request();
    } else {
        motion_resume();
    }
}
static void park_interleave(void) {
    s_motion_task = (TaskHandle_t)1;
    g_hung = true;
    g_on_park = park_script;
    assert(!motion_park());   /* nothing asked: no park */
    s_motion_gen = ~0u;
    assert(motion_request() == 1 && atomic_load(&s_motion_req) == 1);   /* past the last word: never 0 */
    motion_resume();
    unsigned first = motion_request();
    unsigned parked = motion_park();
    assert(g_park_step == 2 && parked && parked != first);   /* the last word it parked on: the new one */
    assert(g_park_seen[0] == first && g_park_seen[1] == parked && atomic_load(&s_motion_ack) == parked);
    assert(!atomic_load(&s_motion_req) && !motion_park());
    unsigned old = atomic_load(&s_motion_ack), next = motion_request();
    assert(next != old && next && atomic_load(&s_motion_ack) == old);   /* no stop for the new word yet */
    g_park_step = 1;   /* the script: only a resume */
    assert(motion_park() == next && g_park_seen[1] == next && atomic_load(&s_motion_ack) == next);
}

/* The real motion task, its stop acknowledged in time but seen by the cut only
 * after the deadline: the cut writes nothing, and the task, told nothing was
 * released, keeps its torque and goes on to release it itself in IDLE. One
 * that was released (a refused cut, in time) takes torque as off. */
static void rejected_ack_keeps_state(void) {
    g_fake = true;
    g_now = 1000000;
    s_spk = s_mic = (esp_codec_dev_handle_t)1;
    start();
    g_mode = MUSE_MODE_IDLE;
    loops(5);   /* settling in the centre, torque still on */
    int at = g_nwrites;
    g_jump_us = (MOTION_STOP_WAIT_MS + 100) * 1000;   /* the cut's first wait wakes past the deadline */
    assert(power_off_low_battery() == ESP_ERR_TIMEOUT && g_below_pct == 0 && g_writes_at_pmu_off == -1);
    assert(count(at, TORQUE) == 0);   /* the cut wrote nothing (the task's own loop went on after) */
    loops(40);
    assert(count(at, TORQUE) == 2);   /* released by the task itself, once settled */
    for (int i = at; i < g_nwrites; i++) assert(g_writes[i].kind != TORQUE || g_writes[i].value == 0);
    /* Torque back on (a turn), then a cut acknowledged in time that the PMU refuses: released by the cut. */
    g_mode = MUSE_MODE_LISTENING;
    loops(3);
    g_mode = MUSE_MODE_IDLE;
    at = g_nwrites;
    assert(power_off_low_battery() == ESP_ERR_INVALID_STATE && count(at, TORQUE) == 2);
    at = g_nwrites;
    loops(40);
    assert(count(at, TORQUE) == 0);   /* nothing left to release */
}

/* ---- Muse's moves and light (stackchan_commands.h) ---- */

/* The value of servo id's last goal at or after write `from` (-1: none). */
static int muse_last_goal(int from, int id) {
    for (int i = g_nwrites - 1; i >= from; i--) {
        if (g_writes[i].kind == GOAL && g_writes[i].id == id) return g_writes[i].value;
    }
    return -1;
}
/* Every goal of servo id from `from` within lo..hi; the least and greatest in *min and *max. */
static bool goals_within(int from, int id, int lo, int hi, int *min, int *max) {
    int a = 1 << 30, b = -1;
    for (int i = from; i < g_nwrites; i++) {
        if (g_writes[i].kind != GOAL || g_writes[i].id != id) continue;
        int v = g_writes[i].value;
        if (v < lo || v > hi) return false;
        if (v < a) a = v;
        if (v > b) b = v;
    }
    if (min) *min = a;
    if (max) *max = b;
    return true;
}

/* Refusals: four moves wait and a fifth is busy (and doesn't wake the screen); listening keeps the head still
 * (the moves queued end, a new one is refused) but the light works; a low battery, a power-off under way or no
 * base refuses both; no servos, the head only. */
static void muse_refusals(void) {
    g_fake = true;
    g_now = 1000000;
    start();
    const char *why;
    for (int i = 0; i < 4; i++) assert(stackchan_move(STACKCHAN_NOD, 0, 0, 0, 0, 1, NULL, &why) == ESP_OK);
    g_asleep = true;
    assert(stackchan_move(STACKCHAN_NOD, 0, 0, 0, 0, 1, NULL, &why) == ESP_ERR_NO_MEM && strstr(why, "busy"));
    assert(g_asleep);
    g_asleep = false;
    loops(1);   /* the first starts: room for one */
    assert(stackchan_move(STACKCHAN_NOD, 0, 0, 0, 0, 1, NULL, &why) == ESP_OK);
    assert(stackchan_move((stackchan_move_kind_t)9, 0, 0, 0, 0, 1, NULL, &why) == ESP_ERR_INVALID_ARG);
    loops(5);
    g_mode = MUSE_MODE_LISTENING;
    loops(2);
    int y = muse_last_goal(0, SERVO_ID_YAW), p = muse_last_goal(0, SERVO_ID_PITCH), at = g_nwrites;
    assert(stackchan_move(STACKCHAN_LOOK, 10, 0, 500, 0, 1, NULL, &why) == ESP_ERR_INVALID_STATE &&
           strstr(why, "listening"));
    assert(stackchan_lights(255, 0, 0, 1000, &why) == ESP_OK && !why);
    loops(40);
    assert(goals_within(at, SERVO_ID_YAW, y, y, NULL, NULL) && goals_within(at, SERVO_ID_PITCH, p, p, NULL, NULL));
    assert(count_of(at, LED, 0, 168 << 8) == 1 && count(at, TORQUE) == 0);
    g_mode = MUSE_MODE_IDLE;
    g_usb = false;
    g_pct = 15;
    loops(1);
    assert(stackchan_move(STACKCHAN_NOD, 0, 0, 0, 0, 1, NULL, &why) == ESP_ERR_INVALID_STATE && strstr(why, "battery"));
    assert(stackchan_lights(0, 255, 0, 1000, &why) == ESP_ERR_INVALID_STATE && strstr(why, "battery"));
    g_usb = true;
    g_pct = 80;
    loops(1);
    assert(stackchan_move(STACKCHAN_NOD, 0, 0, 0, 0, 1, NULL, &why) == ESP_OK);
    atomic_store(&s_motion_req, 7);   /* a power-off asked (the task doesn't run meanwhile) */
    assert(stackchan_move(STACKCHAN_NOD, 0, 0, 0, 0, 1, NULL, &why) == ESP_ERR_INVALID_STATE && strstr(why, "powering"));
    assert(stackchan_lights(1, 2, 3, 1000, &why) == ESP_ERR_INVALID_STATE);
    atomic_store(&s_motion_req, 0);
    g_mode = MUSE_MODE_OFF;   /* the goodbye */
    assert(stackchan_move(STACKCHAN_NOD, 0, 0, 0, 0, 1, NULL, &why) == ESP_ERR_INVALID_STATE && strstr(why, "powering"));
    g_mode = MUSE_MODE_IDLE;
    i2c_master_dev_handle_t base = s_py32_dev;
    s_py32_dev = NULL;
    assert(stackchan_move(STACKCHAN_NOD, 0, 0, 0, 0, 1, NULL, &why) == ESP_ERR_INVALID_STATE && strstr(why, "base"));
    assert(stackchan_lights(1, 2, 3, 1000, &why) == ESP_ERR_INVALID_STATE && strstr(why, "base"));
    s_py32_dev = base;
    s_servos_ready = false;
    assert(stackchan_move(STACKCHAN_NOD, 0, 0, 0, 0, 1, NULL, &why) == ESP_ERR_INVALID_STATE && strstr(why, "servos"));
    assert(stackchan_lights(1, 2, 3, 1000, &why) == ESP_OK);
    s_servos_ready = true;
    s_body_5v = false;   /* the body's 5 V didn't come on: the lights only */
    assert(stackchan_lights(1, 2, 3, 1000, &why) == ESP_ERR_INVALID_STATE && strstr(why, "no power"));
    assert(stackchan_move(STACKCHAN_NOD, 0, 0, 0, 0, 1, NULL, &why) == ESP_OK);
    s_body_5v = true;
    s_body_fault = true;   /* the body's power unconfirmed: both, with the reason */
    assert(stackchan_move(STACKCHAN_NOD, 0, 0, 0, 0, 1, NULL, &why) == ESP_ERR_INVALID_STATE && strstr(why, "power"));
    assert(stackchan_lights(1, 2, 3, 1000, &why) == ESP_ERR_INVALID_STATE && strstr(why, "power"));
    s_body_fault = false;
}

/* A command arriving just as the screen goes dark: it wakes the screen and queues while the motion task reads
 * it dark; its move isn't cancelled with the dark screen's, and runs. */
static void muse_command_wakes_as_it_goes_dark(void) {
    const char *why;
    assert(stackchan_move(STACKCHAN_NOD, 0, 0, 0, 0, 1, NULL, &why) == ESP_OK && !g_asleep);
}
static void muse_dark_race(void) {
    g_fake = true;
    g_now = 1000000;
    g_fb_yaw = YAW_CENTER;
    start();
    g_mode = MUSE_MODE_THINKING;
    loops(4);
    g_asleep = true;
    g_asleep_hook = muse_command_wakes_as_it_goes_dark;
    loops(1);   /* read dark (the command came meanwhile): torque off once */
    assert(!g_asleep && !g_asleep_hook);
    int at = g_nwrites;
    loops(20);
    int lo, hi;
    assert(goals_within(at, SERVO_ID_PITCH, PITCH_MIN, PITCH_MAX, &lo, &hi) && lo < PITCH_CENTER);   /* the nod */
    g_fb_yaw = -1;
}

/* A command whose check passed just before the motion task found the battery low: refused as it queues,
 * nothing moves and nothing lights. */
static void muse_battery_goes_low(void) {
    taskENTER_CRITICAL(&s_muse_lock);   /* what the motion task does, under the plans' lock */
    s_muse_low = true;
    sc_head_cancel(&s_muse_head);
    sc_light_cancel(&s_muse_light);
    taskEXIT_CRITICAL(&s_muse_lock);
}
static void muse_low_race(void) {
    g_fake = true;
    g_now = 1000000;
    start();
    loops(2);
    g_usb = false;
    g_pct = 15;
    const char *why;
    g_asleep_hook = muse_battery_goes_low;
    assert(stackchan_move(STACKCHAN_NOD, 0, 0, 0, 0, 1, NULL, &why) == ESP_ERR_INVALID_STATE && strstr(why, "battery"));
    assert(!g_asleep_hook);
    taskENTER_CRITICAL(&s_muse_lock);
    s_muse_low = false;   /* the verdict healthy again, before the light's race */
    taskEXIT_CRITICAL(&s_muse_lock);
    g_asleep_hook = muse_battery_goes_low;
    assert(stackchan_lights(255, 0, 0, 1000, &why) == ESP_ERR_INVALID_STATE && strstr(why, "battery"));
    assert(!g_asleep_hook && !s_muse_light.on);
    int at = g_nwrites;
    loops(20);
    assert(count_of(at, TORQUE, SERVO_ID_YAW, 1) == 0 && count(at, GOAL) == 0 && count_of(at, LED, 0, 168 << 8) == 0);
    g_usb = true;
    g_pct = 80;
}

/* Muse's colour goes dark however its plan ends: when the battery goes low and the screen dark in one loop;
 * after 0 s, with the screen going dark at once; and on time in idle while a long look holds the head (idle's
 * settle waits for the head). */
static void muse_lights_go_dark(void) {
    g_fake = true;
    g_now = 1000000;
    g_fb_yaw = YAW_CENTER;
    start();
    loops(40);
    const char *why;
    int at = g_nwrites, red = 168 << 8;
    assert(stackchan_lights(255, 0, 0, 60000, &why) == ESP_OK);
    loops(2);
    assert(count_of(at, LED, 0, red) == 1);
    g_usb = false;
    g_pct = 15;
    g_asleep = true;
    loops(1);
    assert(g_writes[g_nwrites - 1].kind == LED && g_writes[g_nwrites - 1].value == 0);
    g_usb = true;
    g_pct = 80;
    g_asleep = false;
    loops(2);
    at = g_nwrites;
    assert(stackchan_lights(255, 0, 0, 60000, &why) == ESP_OK);
    loops(2);
    assert(stackchan_lights(0, 0, 0, 0, &why) == ESP_OK);
    g_asleep = true;
    loops(1);
    assert(count(at, LED) == 2 && g_writes[g_nwrites - 1].kind == LED && g_writes[g_nwrites - 1].value == 0);
    g_asleep = false;
    loops(60);   /* idle, settled */
    assert(stackchan_move(STACKCHAN_LOOK, 30, 0, 300, 10000, 1, NULL, &why) == ESP_OK);
    assert(stackchan_lights(255, 0, 0, 1000, &why) == ESP_OK);
    at = g_nwrites;
    loops(24);   /* 960 ms */
    assert(count(at, LED) == 1 && count_of(at, LED, 0, red) == 1);
    loops(3);    /* past 1 s: dark, the look still held */
    assert(count(at, LED) == 2 && count_of(at, LED, 0, 0) == 1 && muse_last_goal(at, SERVO_ID_YAW) == YAW_CENTER + 96);
    g_fb_yaw = -1;
}

/* A look's hold ended by the dark screen doesn't come back with a gesture after it: the nod plays, blends
 * back, and idle's settle lets torque go. */
static void muse_cancelled_hold_stays_gone(void) {
    g_fake = true;
    g_now = 1000000;
    g_fb_yaw = YAW_CENTER;
    start();
    loops(40);
    const char *why;
    assert(stackchan_move(STACKCHAN_LOOK, 30, 0, 300, 60000, 1, NULL, &why) == ESP_OK);
    loops(20);
    g_asleep = true;
    loops(2);
    g_asleep = false;
    loops(2);
    int at = g_nwrites;
    assert(stackchan_move(STACKCHAN_NOD, 0, 0, 0, 0, 1, NULL, &why) == ESP_OK);
    loops(18 + 16 + 40);   /* the nod, the blend back, idle's settle */
    assert(count_of(at, TORQUE, SERVO_ID_YAW, 0) == 1 && count_of(at, TORQUE, SERVO_ID_PITCH, 0) == 1);
    int done = g_nwrites;
    loops(50);
    assert(g_nwrites == done);
    g_fb_yaw = -1;
}

/* A pitch stall during Muse's moves is caught as during the patterns': the limit it sets holds every later goal. */
static void muse_stall(void) {
    g_fake = true;
    g_now = 1000000;
    g_fb_yaw = YAW_CENTER;
    start();
    loops(40);
    g_fb_pos = 700;   /* the head won't go past 700: stuck, and drawing current */
    g_fb_current = 400;
    const char *why;
    assert(stackchan_move(STACKCHAN_LOOK, 0, 50, 400, 1000, 1, NULL, &why) == ESP_OK);
    loops(15);
    assert(s_pitch_stall.runtime_max == 700);
    int at = g_nwrites;
    loops(10);
    assert(goals_within(at, SERVO_ID_PITCH, PITCH_MIN, 700, NULL, NULL));
    g_fb_pos = 690;
    g_fb_current = 0;
    g_fb_yaw = -1;
}

/* A failed power-off ends Muse's moves and colour with its park: the task goes on with its own patterns. */
static void muse_power_off_ends_them(void) {
    g_fake = true;
    g_now = 1000000;
    g_fb_yaw = YAW_CENTER;
    s_spk = s_mic = (esp_codec_dev_handle_t)1;
    start();
    g_mode = MUSE_MODE_SPEAKING;
    loops(4);
    const char *why;
    assert(stackchan_move(STACKCHAN_LOOK, 40, 0, 300, 60000, 1, NULL, &why) == ESP_OK);
    assert(stackchan_lights(255, 0, 0, 60000, &why) == ESP_OK);
    loops(12);
    assert(muse_last_goal(0, SERVO_ID_YAW) == YAW_CENTER + 128);
    assert(power_off() == ESP_FAIL);   /* the PMU refused */
    int at = g_writes_at_pmu_off;
    loops(10);
    assert(count(at, GOAL) >= 4 && goals_within(at, SERVO_ID_YAW, YAW_CENTER - 40, YAW_CENTER + 40, NULL, NULL));
    assert(count_of(at, LED, 0, 168 << 8) == 0 && count(at, LED) >= 5);   /* the speaking colours, every loop */
    g_fb_yaw = -1;
}

/* Listening ends the moves queued and under way, for good: after it the idle settles from where it held. */
static void muse_listening_ends_moves(void) {
    g_fake = true;
    g_now = 1000000;
    start();
    loops(40);
    const char *why;
    g_fb_yaw = YAW_CENTER;
    for (int i = 0; i < 3; i++) assert(stackchan_move(STACKCHAN_NOD, 0, 0, 0, 0, 2, NULL, &why) == ESP_OK);
    loops(5);
    g_mode = MUSE_MODE_LISTENING;
    loops(3);
    g_mode = MUSE_MODE_IDLE;
    int at = g_nwrites, shown = g_refreshes;
    loops(40);
    settled(at, shown);
    at = g_nwrites;
    loops(100);
    assert(g_nwrites == at);
    g_fb_yaw = -1;
}

/* The battery going low in the middle of a move ends it that loop: torque off and no more goals. */
static void muse_low_mid_move(void) {
    g_fake = true;
    g_now = 1000000;
    g_fb_yaw = YAW_CENTER;
    start();
    loops(40);
    const char *why;
    assert(stackchan_move(STACKCHAN_LOOK_AROUND, 0, 0, 0, 0, 2, NULL, &why) == ESP_OK);
    loops(10);
    g_usb = false;
    g_pct = 15;
    int at = g_nwrites;
    loops(1);
    assert(count_of(at, TORQUE, SERVO_ID_YAW, 0) == 1 && count_of(at, TORQUE, SERVO_ID_PITCH, 0) == 1);
    at = g_nwrites;
    loops(60);
    assert(count(at, GOAL) == 0 && count_of(at, TORQUE, SERVO_ID_YAW, 1) == 0);
    g_usb = true;
    g_pct = 80;
    g_fb_yaw = -1;
}

/* The screen going dark, or listening, while the servos are asked where the head is: no torque and no goal of
 * Muse's from that loop; the next one ends the move. */
static void muse_go_dark(void) { g_asleep = true; }
static void muse_start_listening(void) { g_mode = MUSE_MODE_LISTENING; }
static void muse_transition_during_feedback(void (*transition)(void)) {
    g_fake = true;
    g_now = 1000000;
    g_fb_yaw = YAW_CENTER;
    start();
    loops(40);   /* settled: torque off */
    const char *why;
    assert(stackchan_move(STACKCHAN_LOOK, 40, 0, 400, 0, 1, NULL, &why) == ESP_OK);
    int at = g_nwrites;
    g_read_hook = transition;
    loops(1);
    assert(!g_read_hook && count_of(at, TORQUE, SERVO_ID_YAW, 1) == 0 && count(at, GOAL) == 0);
    loops(20);
    if (transition == muse_go_dark) {
        assert(count_of(at, TORQUE, SERVO_ID_YAW, 1) == 0 && count(at, GOAL) == 0);
    } else {   /* listening takes torque and holds the centre: none of Muse's goals */
        assert(goals_within(at, SERVO_ID_YAW, YAW_CENTER, YAW_CENTER, NULL, NULL));
    }
    g_asleep = false;
    g_mode = MUSE_MODE_IDLE;
    int later = g_nwrites;
    loops(60);
    assert(goals_within(later, SERVO_ID_YAW, YAW_CENTER, YAW_CENTER, NULL, NULL));   /* ended, not resumed */
    g_fb_yaw = -1;
}
static void muse_dark_during_feedback(void) { muse_transition_during_feedback(muse_go_dark); }
static void muse_listen_during_feedback(void) { muse_transition_during_feedback(muse_start_listening); }

/* A colour asked just as the screen goes dark (the call saw it awake, the motion task saw it dark first): it never
 * shows while dark, and doesn't come back after. */
static void muse_dark_first(void) {
    g_asleep = true;
    loops(1);   /* the motion task: dark */
}
static void muse_light_reverse_race(void) {
    g_fake = true;
    g_now = 1000000;
    start();
    loops(40);
    const char *why;
    int at = g_nwrites;
    g_asleep_hook = muse_dark_first;
    assert(stackchan_lights(255, 0, 0, 2000, &why) == ESP_OK);   /* it saw the screen awake */
    loops(10);
    assert(count_of(at, LED, 0, 168 << 8) == 0);
    g_asleep = false;
    loops(10);
    assert(count_of(at, LED, 0, 168 << 8) == 0);
}

/* A failed black is written again: Muse's colour when the screen goes dark, the refreshes refused twice. */
static void muse_off_writes_retry(void) {
    g_fake = true;
    g_now = 1000000;
    start();
    loops(40);
    const char *why;
    assert(stackchan_lights(255, 0, 0, 60000, &why) == ESP_OK);
    loops(2);
    int shown = g_refreshes;
    g_refresh_refuse = 2;   /* the next two refreshes don't show */
    g_asleep = true;
    loops(1);
    assert(g_refreshes == shown);
    loops(3);
    assert(g_refreshes == shown + 1 && g_writes[g_nwrites - 1].kind == LED && g_writes[g_nwrites - 1].value == 0);
    int at = g_nwrites;
    loops(10);
    assert(g_nwrites == at);   /* dark at last, and nothing more */
    g_asleep = false;
}

/* A command racing a power-off: one whose check passed just before the request is refused as it queues. */
static void muse_power_off_asked(void) { atomic_store(&s_motion_req, 7); }
static void muse_power_off_race(void) {
    g_fake = true;
    g_now = 1000000;
    start();
    loops(40);   /* settled: nothing more on the bus */
    const char *why;
    g_asleep = true;   /* so the call asks, and the hook runs */
    g_asleep_hook = muse_power_off_asked;
    assert(stackchan_move(STACKCHAN_NOD, 0, 0, 0, 0, 1, NULL, &why) == ESP_ERR_INVALID_STATE && strstr(why, "powering"));
    atomic_store(&s_motion_req, 0);
    g_asleep_hook = muse_power_off_asked;
    assert(stackchan_lights(255, 0, 0, 1000, &why) == ESP_ERR_INVALID_STATE && strstr(why, "powering"));
    atomic_store(&s_motion_req, 0);
    g_asleep = false;
    int at = g_nwrites;
    loops(20);
    assert(count(at, GOAL) == 0 && count(at, LED) == 0);
}

/* A move queued in a settled idle when the mode takes torque the same loop starts from where the servos say the
 * head is, not from the last goals; with the yaw silent it keeps asking its MUSE_POSE_TRIES loops (the pattern's
 * goals meanwhile), on either loop parity, then Muse's look. */
static void muse_mode_takes_torque(int extra) {
    g_fake = true;
    g_now = 1000000;
    g_fb_yaw = 650;   /* turned by hand while torque was off */
    start();
    loops(40 + extra);
    const char *why;
    assert(stackchan_move(STACKCHAN_LOOK, 50, 0, 500, 0, 1, NULL, &why) == ESP_OK);
    int at = g_nwrites;
    g_mode = MUSE_MODE_BOOT;   /* a mode that takes torque, its goal the centre */
    loops(1);
    assert(count_of(at, READ, SERVO_ID_YAW, 0) == 1 && muse_last_goal(at, SERVO_ID_YAW) == 650);
    g_mode = MUSE_MODE_IDLE;
    loops(100);   /* the look, its blend back and idle's settle: torque off */
    g_fb_yaw = -1;
    assert(stackchan_move(STACKCHAN_LOOK, 50, 0, 500, 0, 1, NULL, &why) == ESP_OK);
    at = g_nwrites;
    g_mode = MUSE_MODE_BOOT;
    loops(MUSE_POSE_TRIES - 1);
    assert(count_of(at, READ, SERVO_ID_YAW, 0) == MUSE_POSE_TRIES - 1);
    assert(goals_within(at, SERVO_ID_YAW, YAW_CENTER, YAW_CENTER, NULL, NULL));   /* the pattern's, not Muse's */
    loops(11);
    assert(muse_last_goal(at, SERVO_ID_YAW) > YAW_CENTER + 40);   /* then Muse's look */
    g_mode = MUSE_MODE_IDLE;
}
static void muse_mode_takes_torque_even(void) { muse_mode_takes_torque(0); }
static void muse_mode_takes_torque_odd(void) { muse_mode_takes_torque(1); }

/* A move asked right after the dark screen cancelled one that was still asking the servos: its own tries. */
static void muse_tries_after_cancel(void) {
    g_fake = true;
    g_now = 1000000;
    start();
    loops(40);
    const char *why;
    assert(stackchan_move(STACKCHAN_LOOK, 50, 0, 500, 0, 1, NULL, &why) == ESP_OK);
    loops(MUSE_POSE_TRIES - 1);   /* the yaw doesn't answer */
    g_asleep = true;
    loops(1);
    int at = g_nwrites;
    assert(stackchan_move(STACKCHAN_LOOK, 50, 0, 500, 0, 1, NULL, &why) == ESP_OK && !g_asleep);
    loops(MUSE_POSE_TRIES - 1);
    assert(count(at, GOAL) == 0 && count(at, TORQUE) == 0);
    loops(1);
    assert(count_of(at, TORQUE, SERVO_ID_YAW, 1) == 1);
}

/* The screen going dark during an ongoing move's stall read: no goal from that loop; nor after a stall confirmed
 * on that read (not even its hold). */
static void muse_dark_during_stall_read(void) {
    g_fake = true;
    g_now = 1000000;
    g_fb_yaw = YAW_CENTER;
    start();
    loops(40);
    const char *why;
    assert(stackchan_move(STACKCHAN_LOOK_AROUND, 0, 0, 0, 0, 1, NULL, &why) == ESP_OK);
    loops(10);
    int at = g_nwrites;
    g_read_hook = muse_go_dark;   /* torque is on: this loop's first read is the stall check's */
    loops(1);
    assert(!g_read_hook && count(at, GOAL) == 0);
    loops(5);
    assert(count(at, GOAL) == 0 && count_of(at, TORQUE, SERVO_ID_YAW, 0) == 1);
    g_asleep = false;
    g_fb_yaw = -1;
}
static int g_transition_at = -1;
static void muse_dark_on_confirming_read(void) {
    if (s_pitch_stall.valid && s_pitch_stall.confirm_count == STALL_CONFIRM_SAMPLES - 1) {
        g_asleep = true;
        g_transition_at = g_nwrites;
    } else {
        g_read_hook = muse_dark_on_confirming_read;
    }
}
static void muse_stall_as_it_goes_dark(void) {
    g_fake = true;
    g_now = 1000000;
    g_fb_yaw = YAW_CENTER;
    start();
    loops(40);
    g_fb_pos = 700;
    g_fb_current = 400;
    const char *why;
    assert(stackchan_move(STACKCHAN_LOOK, 0, 50, 400, 1000, 1, NULL, &why) == ESP_OK);
    g_read_hook = muse_dark_on_confirming_read;
    loops(15);
    assert(g_transition_at >= 0 && s_pitch_stall.runtime_max == 700 && count(g_transition_at, GOAL) == 0);
    g_read_hook = NULL;
    g_asleep = false;
    g_fb_pos = 690;
    g_fb_current = 0;
    g_fb_yaw = -1;
}

/* Muse's colour ending as the speaking pattern takes the LEDs back, that refresh refused and then the dark
 * screen's blacks too: the black is written again until it shows. */
static void muse_takeover_refused(void) {
    g_fake = true;
    g_now = 1000000;
    start();
    g_mode = MUSE_MODE_SPEAKING;
    loops(4);
    const char *why;
    assert(stackchan_lights(255, 0, 0, 200, &why) == ESP_OK);
    loops(5);   /* red, held */
    g_refresh_refuse = 3;
    loops(1);   /* its end: the pattern's colour, not shown */
    g_asleep = true;
    int shown = g_refreshes;
    loops(1);   /* dark: the black, and the same loop's second try, not shown */
    assert(g_refreshes == shown);
    loops(2);
    assert(g_refreshes == shown + 1 && g_writes[g_nwrites - 1].kind == LED && g_writes[g_nwrites - 1].value == 0);
    int at = g_nwrites;
    loops(10);
    assert(g_nwrites == at);
    g_asleep = false;
}

/* A failed power-off whose release's black didn't show, the goodbye on screen: the task writes the black itself. */
static void muse_pending_after_power_off(void) {
    g_fake = true;
    g_now = 1000000;
    s_spk = s_mic = (esp_codec_dev_handle_t)1;
    start();
    g_mode = MUSE_MODE_SPEAKING;
    loops(4);
    const char *why;
    assert(stackchan_lights(255, 0, 0, 60000, &why) == ESP_OK);
    loops(2);
    g_mode = MUSE_MODE_OFF;   /* the goodbye: dark, torque and LEDs off */
    loops(2);
    g_refresh_refuse = 1;   /* the cut's own black not shown */
    int shown = g_refreshes;
    assert(power_off() == ESP_FAIL);
    loops(2);   /* still in the goodbye: what the cut couldn't show, the task does */
    assert(g_refreshes == shown + 1 && g_writes[g_nwrites - 1].kind == LED && g_writes[g_nwrites - 1].value == 0);
    int at = g_nwrites;
    loops(10);
    assert(g_nwrites == at);
}

static void muse_recording_starts(void) { g_mode = MUSE_MODE_LISTENING; }

/* Recording that starts as a move queues: refused, not queued and then dropped. */
static void muse_listening_as_it_queues(void) {
    g_fake = true;
    g_now = 1000000;
    start();
    const char *why;
    g_asleep_hook = muse_recording_starts;   /* the call reads the screen just before it queues */
    assert(stackchan_move(STACKCHAN_NOD, 0, 0, 0, 0, 1, NULL, &why) == ESP_ERR_INVALID_STATE && strstr(why, "listening"));
    assert(!sc_head_busy(&s_muse_head));
    g_mode = MUSE_MODE_IDLE;
}

/* A talk press holds the head still from the press: while the mic ring is on (the mode still idle, before
 * listening), head commands are refused, a move under way ends, and the head stays where it was (idle's own goal,
 * the centre, doesn't take it back); the lights still work; once the press is over, moves are taken again. */
static void muse_talk_press_still(void) {
    g_fake = true;
    g_now = 1000000;
    g_fb_yaw = YAW_CENTER;
    start();
    loops(40);
    const char *why;
    assert(stackchan_move(STACKCHAN_LOOK, 40, 20, 300, 60000, 1, NULL, &why) == ESP_OK);
    loops(12);   /* there, holding: off the centre */
    assert(sc_head_busy(&s_muse_head));
    int y0 = last_goal(g_nwrites, SERVO_ID_YAW), p0 = last_goal(g_nwrites, SERVO_ID_PITCH);
    assert(y0 != YAW_CENTER && p0 != PITCH_CENTER);
    g_ring = true;   /* the press: capturing, the mode still idle */
    assert(stackchan_move(STACKCHAN_NOD, 0, 0, 0, 0, 1, NULL, &why) == ESP_ERR_INVALID_STATE && strstr(why, "listening"));
    int at = g_nwrites;
    loops(IDLE_SETTLE_LOOPS + 2);   /* both parities, and past idle's settle */
    assert(!sc_head_busy(&s_muse_head));
    assert(count_of(at, GOAL, SERVO_ID_YAW, y0) > 0 && count_of(at, GOAL, SERVO_ID_PITCH, p0) > 0);   /* held */
    assert(goals_within(at, SERVO_ID_YAW, y0, y0, NULL, NULL) && goals_within(at, SERVO_ID_PITCH, p0, p0, NULL, NULL));
    assert(stackchan_lights(0, 0, 255, 1000, &why) == ESP_OK);
    g_ring = false;
    assert(stackchan_move(STACKCHAN_NOD, 0, 0, 0, 0, 1, NULL, &why) == ESP_OK);
    g_fb_yaw = -1;
}

/* A colour that wakes the screen while an old move's stall read is out: that frame's goals don't go. */
static void muse_dark_and_a_colour(void) {
    g_asleep = true;
    const char *why;
    assert(stackchan_lights(255, 0, 0, 1000, &why) == ESP_OK && !g_asleep);
}
static void muse_wake_during_stall_read(void) {
    g_fake = true;
    g_now = 1000000;
    g_fb_yaw = YAW_CENTER;
    start();
    loops(40);
    const char *why;
    assert(stackchan_move(STACKCHAN_LOOK_AROUND, 0, 0, 0, 0, 1, NULL, &why) == ESP_OK);
    loops(10);
    int at = g_nwrites;
    g_read_hook = muse_dark_and_a_colour;   /* torque is on: this loop's first read is the stall check's */
    loops(1);
    assert(!g_read_hook && count(at, GOAL) == 0 && !sc_head_busy(&s_muse_head));
    g_fb_yaw = -1;
}

/* A talk press seen only by a frame's own check (during its stall read), over by the next loop: the move ended
 * there, it doesn't resume. */
static void muse_ring_on(void) { g_ring = true; }
static void muse_short_press_during_a_read(void) {
    g_fake = true;
    g_now = 1000000;
    g_fb_yaw = YAW_CENTER;
    start();
    loops(40);
    const char *why;
    assert(stackchan_move(STACKCHAN_LOOK_AROUND, 0, 0, 0, 0, 1, NULL, &why) == ESP_OK);
    loops(10);
    g_read_hook = muse_ring_on;   /* torque is on: this loop's first read is the stall check's */
    loops(1);
    g_ring = false;
    assert(!g_read_hook && !sc_head_busy(&s_muse_head));
    g_fb_yaw = -1;
}

/* A move that wakes the screen during the old move's last pose read: that read isn't the new move's; the new one
 * gets its own tries. */
static void muse_wake_and_requeue(void) {
    g_asleep = true;
    const char *why;
    assert(stackchan_move(STACKCHAN_LOOK, -50, 0, 500, 0, 1, NULL, &why) == ESP_OK && !g_asleep);
}
static void muse_tries_across_a_read_wake(void) {
    g_fake = true;
    g_now = 1000000;
    start();
    loops(40);
    const char *why;
    assert(stackchan_move(STACKCHAN_LOOK, 50, 0, 500, 0, 1, NULL, &why) == ESP_OK);
    loops(MUSE_POSE_TRIES - 1);   /* the yaw doesn't answer */
    int at = g_nwrites;
    g_read_hook = muse_wake_and_requeue;   /* during the last try's read */
    loops(1);
    assert(!g_read_hook && count(at, GOAL) == 0 && count(at, TORQUE) == 0 && s_muse_head.n == 1);
    loops(MUSE_POSE_TRIES - 1);
    assert(count(at, GOAL) == 0 && count(at, TORQUE) == 0);
    loops(1);
    assert(count_of(at, TORQUE, SERVO_ID_YAW, 1) == 1);
}

/* A move from torque off: torque comes on only with the frame's goals, after its last check. A press during a read
 * of that loop leaves torque as it was, never on with no goal sent. */
static void muse_torque_with_its_goals(void) {
    g_fake = true;
    g_now = 1000000;
    g_fb_yaw = YAW_CENTER;
    start();
    loops(IDLE_SETTLE_LOOPS + 10);   /* settled: torque off */
    const char *why;
    assert(stackchan_move(STACKCHAN_LOOK, 40, 0, 300, 1000, 1, NULL, &why) == ESP_OK);
    int at = g_nwrites;
    g_read_hook = muse_ring_on;
    g_read_skip = 2;   /* past the pose's two reads: any read after them in this loop */
    loops(1);
    assert(count_of(at, TORQUE, SERVO_ID_YAW, 1) == 0 || count(at, GOAL) > 0);
    g_read_hook = NULL;
    g_read_skip = 0;
    g_ring = false;
    g_fb_yaw = -1;
}

/* A move that wakes the screen, the old one still asking the servos and no loop in between: its own tries. */
static void muse_tries_after_wake(void) {
    g_fake = true;
    g_now = 1000000;
    start();
    loops(40);
    const char *why;
    assert(stackchan_move(STACKCHAN_LOOK, 50, 0, 500, 0, 1, NULL, &why) == ESP_OK);
    loops(MUSE_POSE_TRIES - 1);   /* the yaw doesn't answer */
    g_asleep = true;
    int at = g_nwrites;
    assert(stackchan_move(STACKCHAN_LOOK, 50, 0, 500, 0, 1, NULL, &why) == ESP_OK && !g_asleep);
    loops(MUSE_POSE_TRIES - 1);
    assert(count(at, GOAL) == 0 && count(at, TORQUE) == 0);
    loops(1);
    assert(count_of(at, TORQUE, SERVO_ID_YAW, 1) == 1);
}

/* A command that wakes the screen ends what was planned before it went dark (the motion task hadn't seen it dark
 * yet): the look under way and the move waiting end, and only the new colour is Muse's. */
static void muse_wake_ends_old_plans(void) {
    g_fake = true;
    g_now = 1000000;
    g_fb_yaw = YAW_CENTER;
    start();
    loops(40);
    const char *why;
    assert(stackchan_move(STACKCHAN_LOOK, 40, 0, 300, 60000, 1, NULL, &why) == ESP_OK);
    assert(stackchan_move(STACKCHAN_NOD, 0, 0, 0, 0, 1, NULL, &why) == ESP_OK);
    loops(10);
    g_asleep = true;   /* dark, and a colour asked before the motion task looks */
    assert(stackchan_lights(255, 0, 0, 1000, &why) == ESP_OK && !g_asleep);
    assert(!sc_head_busy(&s_muse_head) && s_muse_light.on);
    /* And a move that wakes it: the colour and the look from before end, the new move waits alone. */
    assert(stackchan_lights(0, 255, 0, 60000, &why) == ESP_OK);
    assert(stackchan_move(STACKCHAN_LOOK, -40, 0, 300, 60000, 1, NULL, &why) == ESP_OK);
    loops(10);
    assert(s_muse_head.owned && s_muse_light.on);   /* there, holding */
    g_asleep = true;
    assert(stackchan_move(STACKCHAN_NOD, 0, 0, 0, 0, 1, NULL, &why) == ESP_OK && !g_asleep);
    assert(!s_muse_head.owned && !s_muse_head.running && s_muse_head.n == 1 && !s_muse_light.on);
    g_fb_yaw = -1;
}

/* A colour asked as the goodbye begins (the refusal passed, the mode turned off before it was set) is refused. */
static void muse_goodbye_begins(void) { g_mode = MUSE_MODE_OFF; }
static void muse_lights_at_the_goodbye(void) {
    g_fake = true;
    g_now = 1000000;
    start();
    loops(40);
    const char *why;
    g_asleep_hook = muse_goodbye_begins;   /* the light reads the screen just before it's set */
    assert(stackchan_lights(255, 0, 0, 1000, &why) == ESP_ERR_INVALID_STATE && strstr(why, "powering"));
    assert(!g_asleep_hook && !s_muse_light.on);
    g_mode = MUSE_MODE_IDLE;
}

/* After a reply, a long look holding the head doesn't hold up idle's dark: the LEDs go dark on time. */
static void muse_idle_dark_during_a_look(void) {
    g_fake = true;
    g_now = 1000000;
    g_fb_yaw = YAW_CENTER;
    start();
    g_mode = MUSE_MODE_SPEAKING;
    loops(4);
    const char *why;
    assert(stackchan_move(STACKCHAN_LOOK, 30, 0, 300, 20000, 1, NULL, &why) == ESP_OK);
    loops(4);
    g_mode = MUSE_MODE_IDLE;
    int at = g_nwrites;
    loops(IDLE_SETTLE_LOOPS + 2);
    assert(sc_head_busy(&s_muse_head) && count_of(at, LED, 0, 0) == 1);
    g_fb_yaw = -1;
}

/* A loop that saw listening, the talk over by the time it would end Muse's moves (during its LED write), and a new
 * move taken meanwhile: that move isn't ended. */
static void muse_talk_ends_and_a_move_comes(void) {
    g_mode = MUSE_MODE_THINKING;
    const char *why;
    assert(stackchan_move(STACKCHAN_NOD, 0, 0, 0, 0, 1, NULL, &why) == ESP_OK);
}
static void muse_listening_seen_late(void) {
    g_fake = true;
    g_now = 1000000;
    g_fb_yaw = YAW_CENTER;
    start();
    g_mode = MUSE_MODE_LISTENING;
    loops(3);
    g_led_hook = muse_talk_ends_and_a_move_comes;
    loops(1);
    assert(!g_led_hook && sc_head_busy(&s_muse_head));
    g_fb_yaw = -1;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "limits")) writer_limits();
    else if (!strcmp(argv[1], "stall")) stall_outside_the_window();
    else if (!strcmp(argv[1], "idle")) idle_writes_nothing_once_settled();
    else if (!strcmp(argv[1], "idle_after_low")) idle_after_a_low_battery_release();
    else if (!strcmp(argv[1], "asleep")) asleep_writes_nothing();
    else if (!strcmp(argv[1], "gaugeless")) low_battery_kept_without_a_percentage();
    else if (!strcmp(argv[1], "listening")) listening_holds_still();
    else if (!strcmp(argv[1], "listening_stalls")) listening_after_opposite_stalls();
    else if (!strcmp(argv[1], "power_off")) power_off_sequence();
    else if (!strcmp(argv[1], "low_battery")) low_battery_sequence();
    else if (!strcmp(argv[1], "park")) park_interleave();
    else if (!strcmp(argv[1], "rejected_ack")) rejected_ack_keeps_state();
    else if (!strcmp(argv[1], "boot_low_battery")) boot_low_battery();
    else if (!strcmp(argv[1], "boot_unread_battery")) boot_unread_battery();
    else if (!strcmp(argv[1], "leds_dark_torque_off")) leds_dark_with_torque_off();
    else if (!strcmp(argv[1], "muse_refusals")) muse_refusals();
    else if (!strcmp(argv[1], "muse_dark_race")) muse_dark_race();
    else if (!strcmp(argv[1], "muse_low_race")) muse_low_race();
    else if (!strcmp(argv[1], "muse_lights_dark")) muse_lights_go_dark();
    else if (!strcmp(argv[1], "muse_hold_gone")) muse_cancelled_hold_stays_gone();
    else if (!strcmp(argv[1], "muse_stall")) muse_stall();
    else if (!strcmp(argv[1], "muse_power_off")) muse_power_off_ends_them();
    else if (!strcmp(argv[1], "muse_listening")) muse_listening_ends_moves();
    else if (!strcmp(argv[1], "muse_low_mid_move")) muse_low_mid_move();
    else if (!strcmp(argv[1], "muse_dark_feedback")) muse_dark_during_feedback();
    else if (!strcmp(argv[1], "muse_listen_feedback")) muse_listen_during_feedback();
    else if (!strcmp(argv[1], "muse_light_race")) muse_light_reverse_race();
    else if (!strcmp(argv[1], "muse_off_retry")) muse_off_writes_retry();
    else if (!strcmp(argv[1], "muse_power_race")) muse_power_off_race();
    else if (!strcmp(argv[1], "muse_mode_torque_even")) muse_mode_takes_torque_even();
    else if (!strcmp(argv[1], "muse_mode_torque_odd")) muse_mode_takes_torque_odd();
    else if (!strcmp(argv[1], "muse_tries_after_cancel")) muse_tries_after_cancel();
    else if (!strcmp(argv[1], "muse_dark_stall")) muse_dark_during_stall_read();
    else if (!strcmp(argv[1], "muse_stall_dark")) muse_stall_as_it_goes_dark();
    else if (!strcmp(argv[1], "muse_takeover_refused")) muse_takeover_refused();
    else if (!strcmp(argv[1], "muse_pending_power_off")) muse_pending_after_power_off();
    else if (!strcmp(argv[1], "muse_listening_queue")) muse_listening_as_it_queues();
    else if (!strcmp(argv[1], "muse_talk_press")) muse_talk_press_still();
    else if (!strcmp(argv[1], "muse_wake_stall_read")) muse_wake_during_stall_read();
    else if (!strcmp(argv[1], "muse_tries_after_wake")) muse_tries_after_wake();
    else if (!strcmp(argv[1], "muse_short_press_read")) muse_short_press_during_a_read();
    else if (!strcmp(argv[1], "muse_tries_read_wake")) muse_tries_across_a_read_wake();
    else if (!strcmp(argv[1], "muse_torque_with_goals")) muse_torque_with_its_goals();
    else if (!strcmp(argv[1], "muse_wake_ends_old")) muse_wake_ends_old_plans();
    else if (!strcmp(argv[1], "muse_lights_goodbye")) muse_lights_at_the_goodbye();
    else if (!strcmp(argv[1], "muse_idle_dark_look")) muse_idle_dark_during_a_look();
    else if (!strcmp(argv[1], "muse_listening_late")) muse_listening_seen_late();
    else return 2;
    return 0;
}
"""


class StackChanMotionTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or not shutil.which(cc[0]):
            raise unittest.SkipTest("C compiler unavailable")
        source = BOARD.read_text()
        start = source.index('#define TAG "stackchan"')
        prelude = source[start:source.index("/* ----", start)]
        # Without the power key's state: only the key reader uses it, and these cases don't take that.
        prelude = re.sub(r"^static [^;\n]*\b(?:s_keys_stale|s_key_read_us|s_hold_wanted|s_hold_applied)\b[^\n]*\n",
                         "", prelude, flags=re.M)
        names = ("clamp_int", "scs_write_pos", "scs_set_torque", "scs_read_feedback", "pitch_stall_reset",
                 "pitch_stall_found", "pitch_check_stall", "py32_write_reg", "py32_write_reg8",
                 "stackchan_set_leds_rgb", "motion_park", "muse_cancel_locked", "muse_log_cancel", "muse_cancel",
                 "muse_head_still", "muse_cancel_if_still", "muse_head", "muse_light_redraw", "leds_black",
                 "leds_pattern", "muse_light", "muse_light_dark", "muse_stale", "muse_refusal", "muse_wake",
                 "stackchan_move", "muse_light_level",
                 "stackchan_lights", "stackchan_motion_task",
                 "motion_release", "power_off_now", "motion_request", "motion_pause", "motion_resume",
                 "power_off", "power_off_low_battery")
        # What the board takes from a shared header: the low-battery cut's hysteresis.
        shared = re.search(r"^#define MUSE_BATTERY_SHUTDOWN_HYSTERESIS_PCT\b.*$", POLICY.read_text(), re.M).group(0)
        code = HEADER + shared + "\n" + prelude + "\n".join(function(source, n) for n in names) + CASES
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        out = Path(tmp.name)
        (out / "stackchan.c").write_text(code)
        (out / "esp_err.h").write_text("/* esp_err_t and its codes: the harness's own, above */\n")
        cls.exe = out / "stackchan"
        subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                        "-Wno-unused-parameter", "-g", *sanitizer_flags(), "-pthread",
                        "-I", str(out), "-I", str(BOARDS), str(out / "stackchan.c"),
                        str(BOARDS / "stackchan_moves.c"), "-o", str(cls.exe), "-lm"], check=True)

    def run_case(self, case):
        result = subprocess.run([str(self.exe), case], capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_goals_stay_inside_each_servos_fixed_window(self):
        self.run_case("limits")

    def test_a_stall_outside_the_window_sets_no_limit_and_holds_nothing(self):
        self.run_case("stall")

    def test_idle_the_motion_task_writes_nothing_once_settled(self):
        self.run_case("idle")

    def test_an_idle_after_a_low_battery_release_takes_no_torque_and_turns_the_leds_off_once(self):
        self.run_case("idle_after_low")

    def test_asleep_the_motion_task_writes_nothing_after_letting_go(self):
        self.run_case("asleep")

    def test_a_reading_without_a_percentage_keeps_the_low_battery_guard(self):
        self.run_case("gaugeless")

    def test_listening_holds_the_head_still_on_the_goals_sent_last(self):
        self.run_case("listening")

    def test_a_listen_after_opposite_stalls_keeps_one_pitch_goal(self):
        self.run_case("listening_stalls")
    def test_a_boot_on_a_low_battery_keeps_the_leds_dark(self):
        self.run_case("boot_low_battery")

    def test_a_boot_on_battery_stays_dark_until_a_reading(self):
        self.run_case("boot_unread_battery")

    def test_the_leds_go_dark_in_idle_with_torque_off(self):
        self.run_case("leds_dark_torque_off")

    def test_power_off_writes_last_and_a_failed_one_resumes_motion(self):
        self.run_case("power_off")

    def test_low_battery_cut_tears_nothing_down_and_a_refused_one_resumes_motion(self):
        self.run_case("low_battery")

    def test_the_motion_task_acknowledges_the_exact_request_it_parks_on(self):
        self.run_case("park")

    def test_a_stop_seen_too_late_leaves_the_motion_tasks_own_state(self):
        self.run_case("rejected_ack")

    def test_muse_is_refused_when_busy_listening_on_a_low_battery_powering_off_or_without_a_base(self):
        self.run_case("muse_refusals")

    def test_a_command_that_wakes_the_screen_as_it_goes_dark_keeps_its_move(self):
        self.run_case("muse_dark_race")

    def test_a_command_is_refused_as_it_queues_once_the_battery_is_low(self):
        self.run_case("muse_low_race")

    def test_muse_colours_go_dark_however_they_end(self):
        self.run_case("muse_lights_dark")

    def test_a_cancelled_looks_hold_doesnt_come_back_with_a_gesture(self):
        self.run_case("muse_hold_gone")

    def test_a_pitch_stall_during_muse_moves_is_caught(self):
        self.run_case("muse_stall")

    def test_a_failed_power_off_ends_muse_moves_and_colour(self):
        self.run_case("muse_power_off")

    def test_listening_ends_muse_moves_for_good(self):
        self.run_case("muse_listening")

    def test_a_low_battery_mid_move_ends_it_that_loop(self):
        self.run_case("muse_low_mid_move")

    def test_the_screen_going_dark_or_listening_while_the_servos_are_asked_sends_nothing_of_muses(self):
        self.run_case("muse_dark_feedback")
        self.run_case("muse_listen_feedback")

    def test_a_colour_asked_as_the_screen_goes_dark_never_shows(self):
        self.run_case("muse_light_race")

    def test_a_failed_black_is_written_again(self):
        self.run_case("muse_off_retry")
        self.run_case("muse_takeover_refused")
        self.run_case("muse_pending_power_off")

    def test_a_command_racing_a_power_off_is_refused_as_it_queues(self):
        self.run_case("muse_power_race")

    def test_a_move_that_came_with_torque_off_asks_the_servos_even_if_the_mode_takes_torque(self):
        self.run_case("muse_mode_torque_even")
        self.run_case("muse_mode_torque_odd")
        self.run_case("muse_tries_after_cancel")

    def test_a_move_queued_as_recording_starts_is_refused(self):
        self.run_case("muse_listening_queue")

    def test_a_talk_press_holds_the_head_from_the_press(self):
        self.run_case("muse_talk_press")

    def test_a_colour_that_wakes_the_screen_drops_an_old_frame(self):
        self.run_case("muse_wake_stall_read")

    def test_a_move_that_wakes_the_screen_gets_its_own_tries(self):
        self.run_case("muse_tries_after_wake")

    def test_a_short_press_seen_during_a_read_ends_the_move(self):
        self.run_case("muse_short_press_read")

    def test_a_wake_during_the_last_pose_read_leaves_the_new_move_its_tries(self):
        self.run_case("muse_tries_read_wake")

    def test_a_move_takes_torque_only_with_its_goals(self):
        self.run_case("muse_torque_with_goals")

    def test_a_command_that_wakes_the_screen_ends_the_plans_from_before(self):
        self.run_case("muse_wake_ends_old")

    def test_a_colour_asked_as_the_goodbye_begins_is_refused(self):
        self.run_case("muse_lights_goodbye")

    def test_a_long_look_doesnt_hold_up_idles_dark(self):
        self.run_case("muse_idle_dark_look")

    def test_a_listening_loop_seen_late_leaves_the_next_move(self):
        self.run_case("muse_listening_late")

    def test_the_screen_going_dark_during_a_moves_stall_read_writes_no_goal(self):
        self.run_case("muse_dark_stall")
        self.run_case("muse_stall_dark")


if __name__ == "__main__":
    unittest.main()
