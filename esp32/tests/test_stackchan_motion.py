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

"""Stack-Chan's servo writer, stall handling, motion task and power-off, from
board_m5stack_stackchan.c, compiled on the host against a fake servo bus and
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


def function(source: str, name: str) -> str:
    match = re.search(r"^static [\w \*]+?\b" + name + r"\([^;{]*\)\s*\{", source, re.M)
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
#define ESP_ERR_NO_MEM 0x101
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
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

static int64_t g_fixed_us = -1;   /* the clock held there (a pattern's phase); -1: real time */
static int64_t esp_timer_get_time(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return g_fixed_us >= 0 ? g_fixed_us : (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* What the board sees. */
static muse_mode_t g_mode = MUSE_MODE_IDLE;
static bool g_asleep, g_usb = true;
static int g_pct = 80, g_mv = 4000;
static muse_mode_t muse_state_mode(float *secs) { if (secs) *secs = 0; return g_mode; }
static float muse_state_level(void) { return 0.5f; }
static muse_power_t muse_state_power(void) { return (muse_power_t){ .usb = g_usb, .battery_pct = g_pct, .battery_mv = g_mv }; }
static bool muse_state_asleep(void) { return g_asleep; }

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
static int uart_write_bytes(uart_port_t port, const char *src, size_t len) {
    (void)port;
    const uint8_t *b = (const uint8_t *)src;
    assert(len >= 8 && b[0] == 0xFF && b[1] == 0xFF);
    if (b[4] == 0x03 && b[5] == 40) record(TORQUE, b[2], b[6]);
    else if (b[4] == 0x03 && b[5] == 42) record(GOAL, b[2], (b[6] << 8) | b[7]);
    else if (b[4] == 0x02) record(READ, b[2], 0);
    else assert(!"unknown servo frame");
    return (int)len;
}
/* The pitch servo's feedback: position, load and current. */
static int g_fb_pos = 690, g_fb_load, g_fb_current;
static bool g_fb_ok = true;
static int uart_flush_input(uart_port_t port) { (void)port; return 0; }
static int uart_wait_tx_done(uart_port_t port, TickType_t t) { (void)port; (void)t; return 0; }
static int uart_read_bytes(uart_port_t port, void *buf, uint32_t len, TickType_t t) {
    (void)port; (void)t;
    if (!g_fb_ok) return 0;
    uint8_t f[21] = { 0xFF, 0xFF, 2, 17, 0 };
    uint8_t *m = f + 5;
    m[0] = (uint8_t)(g_fb_pos >> 8); m[1] = (uint8_t)g_fb_pos;
    m[4] = (uint8_t)(g_fb_load >> 8); m[5] = (uint8_t)g_fb_load;
    m[13] = (uint8_t)(g_fb_current >> 8); m[14] = (uint8_t)g_fb_current;
    uint8_t sum = 0;
    for (int k = 2; k < 20; k++) sum += f[k];
    f[20] = (uint8_t)~sum;
    assert(len >= sizeof(f));
    memcpy(buf, f, sizeof(f));
    return sizeof(f);
}
static esp_err_t i2c_master_transmit(i2c_master_dev_handle_t dev, const uint8_t *buf, size_t len, int timeout) {
    (void)dev; (void)len; (void)timeout;
    if (buf[0] == 0x30) record(LED, 0, buf[1] | buf[2] << 8);   /* the LED RAM: the first LED's RGB565 */
    return ESP_OK;
}

/* Scheduling: the motion task and the test take turns, one loop at a time. */
static void vTaskDelay(TickType_t ticks) {
    (void)ticks;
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
    g_parked = true;
    sem_post(&g_done);   /* parked: the test goes on */
    sem_wait(&g_notify);
    g_parked = false;
    return 1;
}
static void xTaskNotifyGive(TaskHandle_t task) {
    (void)task;
    sem_post(&g_notify);
    sem_wait(&g_done);   /* until the task's next delay */
}

/* power_off's own steps. */
static esp_err_t g_pmu_off_result = ESP_FAIL;
static int g_writes_at_pmu_off = -1;
static esp_err_t bsp_display_backlight_off(void) { return ESP_OK; }
static bool bsp_display_lock(int ms) { (void)ms; return true; }
static void bsp_display_unlock(void) {}
static esp_err_t lvgl_port_stop(void) { return ESP_OK; }
static int esp_codec_dev_close(esp_codec_dev_handle_t dev) { (void)dev; return 0; }
static esp_err_t muse_pmu_power_off(void) { g_writes_at_pmu_off = g_nwrites; return g_pmu_off_result; }
"""

CASES = r"""
static void *task_main(void *arg) { stackchan_motion_task(arg); return NULL; }
static void start(void) {
    s_servos_ready = true;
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
    for (int i = 0; i < 6; i++) assert(!pitch_check_stall(690));
    assert(s_pitch_stall.runtime_min == PITCH_MIN && s_pitch_stall.runtime_max == PITCH_MAX);
    assert(count(0, GOAL) == 0);
    /* Inside the window a stall still sets the limit and holds there. */
    g_fb_pos = 700;
    bool stalled = false;
    for (int i = 0; i < 6 && !stalled; i++) stalled = pitch_check_stall(760);
    assert(stalled && s_pitch_stall.runtime_max == 700 && s_pitch_stall.runtime_min == PITCH_MIN);
    assert(g_writes[g_nwrites - 1].kind == GOAL && g_writes[g_nwrites - 1].value == 700);
}

/* Asleep: torque and LEDs off once, then nothing on the bus, not even the
 * idle glance on USB; awake again, the head moves. */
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
    loops(800);   /* past the 30 s glance */
    assert(g_nwrites == at);
    g_mode = MUSE_MODE_OFF;
    g_asleep = false;
    loops(20);
    assert(g_nwrites == at);
    g_mode = MUSE_MODE_LISTENING;
    loops(4);
    assert(count(at, TORQUE) == 2 && count(at, GOAL) >= 2 && count(at, LED) == 4);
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

/* power_off: the motion task stops between writes, power_off's torque-off
 * and LEDs-off are the last writes; if it fails the task carries on. */
static void power_off_sequence(void) {
    start();
    g_mode = MUSE_MODE_SPEAKING;
    loops(4);
    g_preempt = true;
    int at = g_nwrites;
    assert(power_off() == ESP_FAIL);   /* the PMU refused */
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

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "limits")) writer_limits();
    else if (!strcmp(argv[1], "stall")) stall_outside_the_window();
    else if (!strcmp(argv[1], "asleep")) asleep_writes_nothing();
    else if (!strcmp(argv[1], "power_off")) power_off_sequence();
    else if (!strcmp(argv[1], "boot_low_battery")) boot_low_battery();
    else if (!strcmp(argv[1], "boot_unread_battery")) boot_unread_battery();
    else if (!strcmp(argv[1], "leds_dark_torque_off")) leds_dark_with_torque_off();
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
        names = ("clamp_int", "scs_write_pos", "scs_set_torque", "scs_read_feedback", "pitch_stall_reset",
                 "pitch_check_stall", "py32_write_reg", "py32_write_reg8", "stackchan_set_leds_rgb", "stackchan_motion_task",
                 "power_off_now", "power_off")
        code = HEADER + prelude + "\n".join(function(source, n) for n in names) + CASES
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        out = Path(tmp.name)
        (out / "stackchan.c").write_text(code)
        cls.exe = out / "stackchan"
        subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                        "-Wno-unused-parameter", "-g", *sanitizer_flags(), "-pthread",
                        str(out / "stackchan.c"), "-o", str(cls.exe), "-lm"], check=True)

    def run_case(self, case):
        result = subprocess.run([str(self.exe), case], capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_goals_stay_inside_each_servos_fixed_window(self):
        self.run_case("limits")

    def test_a_stall_outside_the_window_sets_no_limit_and_holds_nothing(self):
        self.run_case("stall")

    def test_asleep_the_motion_task_writes_nothing_after_letting_go(self):
        self.run_case("asleep")

    def test_a_boot_on_a_low_battery_keeps_the_leds_dark(self):
        self.run_case("boot_low_battery")

    def test_a_boot_on_battery_stays_dark_until_a_reading(self):
        self.run_case("boot_unread_battery")

    def test_the_leds_go_dark_in_idle_with_torque_off(self):
        self.run_case("leds_dark_torque_off")

    def test_power_off_writes_last_and_a_failed_one_resumes_motion(self):
        self.run_case("power_off")


if __name__ == "__main__":
    unittest.main()
