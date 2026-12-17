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

"""The Stack-Chan body's 5 V switch-on (body_power_on() in board_m5stack_stackchan.c), its switch-off for a CoreS3
with no body, and SAFE mode's switch-off, compiled on the host against a fake AXP2101, a fake AW9523 and a fake of
the BSP's expander driver (its copy of the outputs skips writes it thinks are done, and changes only on writes it
saw succeed), with I2C faults injected: writes that land but report a failure, writes that never land (each taking
its timeout on the fake clock), and reads that fail."""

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
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_TIMEOUT 0x107
static char g_log[8192];
#define LOG_(...) do { size_t n_ = strlen(g_log); snprintf(g_log + n_, sizeof(g_log) - n_, __VA_ARGS__); \
                       strncat(g_log, "\n", sizeof(g_log) - strlen(g_log) - 1); } while (0)
#define ESP_LOGI(tag, ...) do { (void)(tag); LOG_(__VA_ARGS__); } while (0)
#define ESP_LOGW(tag, ...) do { (void)(tag); LOG_(__VA_ARGS__); } while (0)
#define ESP_LOGE(tag, ...) do { (void)(tag); LOG_(__VA_ARGS__); } while (0)
static const char *TAG = "stackchan";
typedef int TickType_t;
#define pdMS_TO_TICKS(ms) (ms)
static int64_t g_us;   /* the fake clock */
static void vTaskDelay(TickType_t ms) { g_us += (int64_t)ms * 1000; }
static void esp_rom_delay_us(uint32_t us) { g_us += us; }
static int64_t esp_timer_get_time(void) { return g_us; }
#define DRIVER_TIMEOUT_US 1000000   /* the BSP driver's I2C timeout, which a lost write of its waits out */

/* Faults, one character an operation: '.' fine; for writes 'l' lands but reports a failure and 'd' is lost (and
 * reports a failure); for reads 'x' fails. Past a string's end, fine. */
static char next_fault(const char **faults) {
    char f = **faults;
    if (f) (*faults)++;
    return f;
}

/* I2C: the AXP2101's REG 23H and the AW9523's output latches. */
typedef struct { int addr; } fake_dev_t;
typedef fake_dev_t *i2c_master_dev_handle_t;
typedef void *i2c_master_bus_handle_t;
typedef enum { I2C_ADDR_BIT_LEN_7 } i2c_addr_bit_len_t;
typedef struct { i2c_addr_bit_len_t dev_addr_length; uint16_t device_address; uint32_t scl_speed_hz; } i2c_device_config_t;
static i2c_master_bus_handle_t bsp_i2c_get_handle(void) { return (void *)1; }
static int g_devs, g_add_refuse_addr = -1;
static esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t bus, const i2c_device_config_t *cfg,
                                           i2c_master_dev_handle_t *out) {
    (void)bus;
    if (cfg->device_address == g_add_refuse_addr) return ESP_FAIL;
    *out = calloc(1, sizeof(fake_dev_t));
    (*out)->addr = cfg->device_address;
    g_devs++;
    return ESP_OK;
}
static esp_err_t i2c_master_bus_rm_device(i2c_master_dev_handle_t dev) { free(dev); g_devs--; return ESP_OK; }

static uint8_t g_uvp = 0x3F;   /* REG 23H, its power-on value */
static uint16_t g_latch;       /* the AW9523's outputs: P1 << 8 | P0 */
static const char *g_pmu_writes = "", *g_pmu_reads = "", *g_aw_writes = "", *g_aw_reads = "";
static void latch_write(uint16_t v);
static char aw_fault(void);
static esp_err_t i2c_master_transmit(i2c_master_dev_handle_t dev, const uint8_t *buf, size_t len, int t) {
    (void)t;
    assert(len == 2);
    if (dev->addr == 0x58) {   /* this board's own latch writes: the precharge pulses (P0), SAFE mode's (P0, P1) */
        assert(buf[0] == 0x02 || buf[0] == 0x03);
        char f = aw_fault();
        if (f != 'd') latch_write(buf[0] == 0x02 ? (uint16_t)((g_latch & 0xFF00) | buf[1])
                                                 : (uint16_t)((g_latch & 0x00FF) | buf[1] << 8));
        if (f == 'd') g_us += (int64_t)t * 1000;
        return f == 'l' || f == 'd' ? ESP_ERR_TIMEOUT : ESP_OK;
    }
    assert(dev->addr == 0x34 && buf[0] == 0x23);
    char f = next_fault(&g_pmu_writes);
    if (f != 'd') g_uvp = buf[1];
    if (f == 'd') g_us += (int64_t)t * 1000;
    return f == 'l' || f == 'd' ? ESP_ERR_TIMEOUT : ESP_OK;
}
static esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t dev, const uint8_t *w, size_t wl, uint8_t *r,
                                             size_t rl, int t) {
    (void)t;
    assert(wl == 1 && rl == 1);
    if (dev->addr == 0x34) {
        assert(w[0] == 0x23);
        if (next_fault(&g_pmu_reads) == 'x') return ESP_FAIL;
        *r = g_uvp;
        return ESP_OK;
    }
    assert(dev->addr == 0x58 && (w[0] == 0x02 || w[0] == 0x03));
    if (next_fault(&g_aw_reads) == 'x') return ESP_FAIL;
    *r = (uint8_t)(w[0] == 0x02 ? g_latch : g_latch >> 8);
    return ESP_OK;
}

/* The BSP's expander driver: its copy of the outputs, changed only by a write that reports success. */
#define IO_EXPANDER_PIN_NUM_1 (1u << 1)
#define IO_EXPANDER_PIN_NUM_15 (1u << 15)
#define BUS IO_EXPANDER_PIN_NUM_1
#define BOOST IO_EXPANDER_PIN_NUM_15
typedef enum { IO_EXPANDER_INPUT, IO_EXPANDER_OUTPUT } esp_io_expander_dir_t;
typedef struct fake_io fake_io_t;
typedef fake_io_t *esp_io_expander_handle_t;
struct fake_io {
    esp_err_t (*read_output_reg)(esp_io_expander_handle_t, uint32_t *);
    esp_err_t (*write_output_reg)(esp_io_expander_handle_t, uint32_t);
    uint32_t copy;
};
static int g_boost_rises, g_bus_rises, g_copy_bus_rises;
static int64_t g_boost_on_us = -1;
static int g_uvp_at_bus = -1;
static int g_aw_n;                    /* AW9523 writes that went out (lost ones included) */
static int64_t g_aw_us[512];          /* when each went out */
static esp_err_t fake_read_output(esp_io_expander_handle_t io, uint32_t *v) { *v = io->copy; return ESP_OK; }
static char aw_fault(void) {
    assert(g_aw_n < 512);
    g_aw_us[g_aw_n++] = g_us;
    return next_fault(&g_aw_writes);
}
static void latch_write(uint16_t v) {
    if ((v & BOOST) && !(g_latch & BOOST)) { g_boost_rises++; g_boost_on_us = g_us; }
    if ((v & BUS) && !(g_latch & BUS)) {
        /* the switch closes only onto a boost already on, settled for 50 ms, and the protection held off */
        assert((g_latch & BOOST) && (v & BOOST) && g_us - g_boost_on_us >= 50000);
        assert((g_uvp & 0x1F) == 0);
        g_bus_rises++;
        if (g_uvp_at_bus < 0) g_uvp_at_bus = g_uvp;
    }
    g_latch = v;
}
static esp_err_t fake_write_output(esp_io_expander_handle_t io, uint32_t v) {
    char f = aw_fault();
    if (f != 'd') latch_write((uint16_t)v);
    if (f == 'd') g_us += DRIVER_TIMEOUT_US;
    if (f == 'l' || f == 'd') return ESP_ERR_TIMEOUT;
    if ((v & BUS) && !(io->copy & BUS)) g_copy_bus_rises++;
    io->copy = v;
    return ESP_OK;
}
static fake_io_t g_io = { fake_read_output, fake_write_output, 0 };
static esp_io_expander_handle_t bsp_io_expander_init(void) {
    assert((g_uvp & 0x1F) == 0x1F);   /* the BSP's reset (which could stop the firmware) only with the protection on */
    return &g_io;
}
static esp_err_t esp_io_expander_set_dir(esp_io_expander_handle_t io, uint32_t mask, esp_io_expander_dir_t d) {
    (void)io; (void)mask; assert(d == IO_EXPANDER_OUTPUT);
    return ESP_OK;
}

/* SAFE mode's others: the bus, the backlight (after the body), the servos (told to let go). */
#define SERVO_ID_YAW 1
#define SERVO_ID_PITCH 2
static esp_err_t g_i2c_init_err;
static esp_err_t bsp_i2c_init(void) { return g_i2c_init_err; }
static int g_latch_at_backlight = -1, g_torque_offs;
static esp_err_t bsp_display_backlight_off(void) { g_latch_at_backlight = g_latch; return ESP_OK; }
static void scs_uart_init(void) {}
static void scs_set_torque(uint8_t id, bool enable) { (void)id; assert(!enable); g_torque_offs++; }
"""

MAIN = r"""
#define BOTH (BUS | BOOST)

static int g_state = -1;
static void on_and_consistent(void) {
    assert(g_state == BODY_POWER_ON);
    assert((g_latch & BOTH) == BOTH && (g_io.copy & BOTH) == BOTH);
    assert(g_uvp == 0x3F && strstr(g_log, "5 V on") && !strstr(g_log, "not confirmed"));
    assert(g_boost_rises == 1 && g_bus_rises == 9);   /* one boost start; eight pulses, then closed */
    assert(g_copy_bus_rises == 1);                      /* the driver's copy holds the switch closed from the close only */
}
static void off_and_consistent(void) {
    assert(g_state == BODY_POWER_OFF);
    assert((g_latch & BOTH) == 0 && (g_io.copy & BOTH) == 0 && g_uvp == 0x3F);
    assert(g_boost_rises <= 1 && !strstr(g_log, "5 V on"));
}
static char g_lost[2][1024];
static int g_lost_n;
static const char *lost(int ok, int n) {   /* ok writes fine, then n lost (two strings at most) */
    char *b = g_lost[g_lost_n++];
    assert(g_lost_n <= 2 && ok + n < (int)sizeof(g_lost[0]));
    memset(b, '.', (size_t)ok);
    memset(b + ok, 'd', (size_t)n);
    b[ok + n] = 0;
    return b;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    const char *c = argv[1];
    if (!strcmp(c, "normal")) {
        g_io.copy = g_latch = 0x0201;   /* pins the BSP had set: kept */
        g_state = (int)body_power_on();
        on_and_consistent();
        assert((g_latch & 0x0201) == 0x0201 && g_uvp_at_bus == 0x20);
    } else if (!strcmp(c, "pmu_unread")) {
        g_pmu_reads = "xxx";   /* the protection's state unknown: nothing touched, and nothing drives the body */
        g_state = (int)body_power_on();
        assert(g_state == BODY_POWER_UNKNOWN && g_latch == 0 && g_boost_rises == 0 && strstr(g_log, "can't be read"));
    } else if (!strcmp(c, "pmu_read_once_lost")) {
        g_uvp = 0x20;   /* the first read fails, the second finds the protection off: back first, then on */
        g_pmu_reads = "x";
        g_state = (int)body_power_on();
        on_and_consistent();
        assert(strstr(g_log, "was off"));
    } else if (!strcmp(c, "uvp_left_off_no_aw")) {
        g_uvp = 0x20;   /* the protection left off and no handle for the expander: put back all the same */
        g_add_refuse_addr = 0x58;
        g_state = (int)body_power_on();
        off_and_consistent();
        assert(g_boost_rises == 0);
    } else if (!strcmp(c, "uvp_left_off_never_back")) {
        g_uvp = 0x20;   /* the protection left off and never back: unknown, the switch never touched */
        g_pmu_writes = lost(0, 400);
        g_state = (int)body_power_on();
        assert(g_state == BODY_POWER_UNKNOWN && g_latch == 0 && g_aw_n == 0 && g_uvp == 0x20);
    } else if (!strcmp(c, "hold_lands_every_write_reports_fail")) {
        g_pmu_writes = "lll";   /* the read-back decides */
        g_state = (int)body_power_on();
        on_and_consistent();
    } else if (!strcmp(c, "hold_never_lands")) {
        g_pmu_writes = "ddd";   /* never held off: the bus stays off */
        g_state = (int)body_power_on();
        off_and_consistent();
        assert(g_boost_rises == 0);
    } else if (!strcmp(c, "hold_unread")) {
        g_pmu_reads = ".xxx";   /* the hold-off's read-backs fail: not held, left off, put back */
        g_state = (int)body_power_on();
        off_and_consistent();
        assert(g_boost_rises == 0);
    } else if (!strcmp(c, "restore_retried")) {
        g_pmu_writes = ".dd";   /* the hold-off fine, the restore's first two lost */
        g_state = (int)body_power_on();
        on_and_consistent();
    } else if (!strcmp(c, "restore_recovers_off")) {
        g_pmu_writes = lost(1, 12);   /* a short outage outlasts the first restore: the body off, then put back */
        g_state = (int)body_power_on();
        off_and_consistent();
        assert(g_bus_rises == 9);
    } else if (!strcmp(c, "restore_never")) {
        g_pmu_writes = lost(1, 200);   /* the protection never back: the body off again, the state unknown */
        g_state = (int)body_power_on();
        assert(g_state == BODY_POWER_UNKNOWN && (g_latch & BOTH) == 0 && (g_io.copy & BOTH) == 0);
        assert(g_uvp == 0x20 && strstr(g_log, "not confirmed back"));
    } else if (!strcmp(c, "restore_lost_switch_off_unconfirmed")) {
        /* on, the restore lost; turning off, the switch-off writes land but report failures: the boost's write opens
         * the switch too, never closes it again */
        g_pmu_writes = ".ddd";
        g_aw_writes = "...................lll";
        g_state = (int)body_power_on();
        off_and_consistent();
    } else if (!strcmp(c, "restore_and_rollback_lost")) {
        /* on, then a long outage: the restore and every roll-back write lost: unknown, said */
        g_pmu_writes = lost(1, 200);
        g_aw_writes = lost(19, 400);
        g_state = (int)body_power_on();
        assert(g_state == BODY_POWER_UNKNOWN && g_uvp == 0x20);
        assert(strstr(g_log, "switch-off not confirmed") && strstr(g_log, "not confirmed back"));
    } else if (!strcmp(c, "boost_lands_reports_fail")) {
        g_aw_writes = ".l";   /* the switch open, then the boost on lands but reports a failure: written again */
        g_state = (int)body_power_on();
        on_and_consistent();
    } else if (!strcmp(c, "boost_lost")) {
        g_aw_writes = ".ddd";   /* the boost never on: off, nothing closed */
        g_aw_reads = "..x";     /* and one roll-back read failing */
        g_state = (int)body_power_on();
        off_and_consistent();
        assert(g_bus_rises == 0);
    } else if (!strcmp(c, "pulse_lands_reports_fail")) {
        g_aw_writes = "..l";   /* the first pulse's on lands, reported failed: opened at once (no on-time), rolled back */
        g_state = (int)body_power_on();
        off_and_consistent();
        assert(g_copy_bus_rises == 0 && g_aw_us[3] == g_aw_us[2]);
    } else if (!strcmp(c, "pulse_off_lost")) {
        g_aw_writes = "...d";   /* the first pulse's off lost: the switch left closed is opened at once, no off dwell */
        g_state = (int)body_power_on();
        off_and_consistent();
        assert(g_aw_us[4] - g_aw_us[3] < BODY_PULSE_TIMEOUT_MS * 1000 + 1000);   /* its own timeout, no dwell */
    } else if (!strcmp(c, "close_lands_reports_fail")) {
        g_aw_writes = "..................l";   /* the switch, the boost, 16 pulse writes, then the close */
        g_state = (int)body_power_on();
        on_and_consistent();   /* written again, so the driver's copy is right for later writes */
    } else if (!strcmp(c, "boost_unread_before_close")) {
        g_aw_reads = "..xxx";   /* the boost can't be read before the close: not closed, rolled back */
        g_state = (int)body_power_on();
        off_and_consistent();
        assert(g_bus_rises == 8);
    } else if (!strcmp(c, "recovery_is_bounded")) {
        /* on, then a long outage, each lost write waiting out its timeout: asked again for about a second, not
         * twenty times whatever they take */
        g_pmu_writes = lost(1, 400);
        g_aw_writes = lost(19, 400);
        g_state = (int)body_power_on();
        assert(g_state == BODY_POWER_UNKNOWN && g_us < 20 * 1000000);
    } else if (!strcmp(c, "no_body_switches_off")) {
        g_state = (int)body_power_on();   /* on, then no body answered: off again */
        on_and_consistent();
        assert(body_power_off());
        assert((g_latch & BOTH) == 0 && (g_io.copy & BOTH) == 0 && g_uvp == 0x3F);
    } else if (!strcmp(c, "no_body_off_retried")) {
        g_state = (int)body_power_on();   /* on; the switch-off's reads fail for a while: asked again, confirmed */
        on_and_consistent();
        g_aw_reads = "xxxxxxxxxxxxxxxxxxxxx";   /* every read of a whole first switch-off */
        assert(body_power_off());
        assert((g_latch & BOTH) == 0 && (g_io.copy & BOTH) == 0);
    } else if (!strcmp(c, "no_body_off_no_aw")) {
        g_state = (int)body_power_on();   /* on; no handle for the latches: the driver told both off, unconfirmed */
        on_and_consistent();
        g_add_refuse_addr = 0x58;
        assert(!body_power_off());
        assert((g_latch & BOTH) == 0);
    } else if (!strcmp(c, "safe_mode")) {
        /* an earlier boot's bus on, the protection off (a crash inside the switch-on): the switch, the boost, the
         * protection, the servos, then the backlight; the expander's other outputs kept */
        g_latch = (uint16_t)(BOTH | 0x0201);
        g_uvp = 0x20;
        safe_display_off();
        assert(g_latch == 0x0201 && g_uvp == 0x3F && g_torque_offs == 2 && g_latch_at_backlight == 0x0201);
    } else if (!strcmp(c, "safe_mode_read_retried")) {
        g_latch = (uint16_t)BOTH;   /* the switch's first read fails: asked again */
        g_aw_reads = "x";
        safe_display_off();
        assert(g_latch == 0 && !strstr(g_log, "not confirmed"));
    } else if (!strcmp(c, "safe_mode_no_aw")) {
        g_latch = (uint16_t)BOTH;   /* no handle for the expander: said, and the rest still done */
        g_uvp = 0x20;
        g_add_refuse_addr = 0x58;
        safe_display_off();
        assert(strstr(g_log, "switch-off not confirmed") && g_uvp == 0x3F && g_torque_offs == 2);
        assert(g_latch_at_backlight == BOTH);
    } else if (!strcmp(c, "safe_mode_pmu_unread")) {
        g_latch = (uint16_t)BOTH;   /* the protection can't be read: said, never guessed */
        g_uvp = 0x20;
        g_pmu_reads = "xxx";
        safe_display_off();
        assert(g_latch == 0 && g_uvp == 0x20 && strstr(g_log, "can't be read"));
    } else if (!strcmp(c, "safe_mode_no_i2c")) {
        g_i2c_init_err = ESP_FAIL;   /* no I2C at all: the servos are still told to let go */
        safe_display_off();
        assert(g_torque_offs == 2 && strstr(g_log, "no I2C"));
    } else if (!strcmp(c, "safe_mode_switch_stuck")) {
        g_latch = (uint16_t)BOTH;   /* the switch never opens: the boost stays on, never off under a closed switch */
        g_aw_writes = "ddd";
        safe_display_off();
        assert(g_latch == BOTH && strstr(g_log, "switch-off not confirmed") && g_torque_offs == 2);
    } else {
        return 2;
    }
    assert(g_devs == 0);   /* its own I2C devices gone */
    return 0;
}
"""

CASES = ("normal", "pmu_unread", "pmu_read_once_lost", "uvp_left_off_no_aw", "uvp_left_off_never_back",
         "hold_lands_every_write_reports_fail", "hold_never_lands", "hold_unread", "restore_retried",
         "restore_recovers_off", "restore_never", "restore_lost_switch_off_unconfirmed", "restore_and_rollback_lost",
         "boost_lands_reports_fail", "boost_lost", "pulse_lands_reports_fail", "pulse_off_lost",
         "close_lands_reports_fail", "boost_unread_before_close", "recovery_is_bounded", "no_body_switches_off",
         "no_body_off_retried", "no_body_off_no_aw", "safe_mode", "safe_mode_read_retried", "safe_mode_no_aw",
         "safe_mode_pmu_unread", "safe_mode_no_i2c", "safe_mode_switch_stuck")


class StackChanBodyPowerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or not shutil.which(cc[0]):
            raise unittest.SkipTest("C compiler unavailable")
        source = BOARD.read_text()
        defines = "".join(line + "\n" for line in source.splitlines()
                          if re.match(r"#define (BODY_|AW9523_|AXP2101_)", line))
        names = ("body_dev", "body_reg_read", "axp2101_uvp_read", "axp2101_uvp_set", "body_pin_write", "body_pin_is",
                 "body_pin_set", "body_off", "body_pulse", "body_recover", "body_power_on_with", "body_power_on",
                 "body_power_off", "safe_latch_clear", "safe_display_off")
        state = re.search(r"typedef enum \{\n    BODY_POWER_OFF.*?\} body_power_t;", source, re.S).group(0)
        code = HEADER + defines + state + "\n\n" + "\n\n".join(function(source, n) for n in names) + MAIN
        cls.tmp = tempfile.TemporaryDirectory()
        out = Path(cls.tmp.name)
        (out / "body.c").write_text(code)
        cls.exe = out / "body"
        subprocess.run([*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", "-g",
                        *sanitizer_flags(), str(out / "body.c"), "-o", str(cls.exe)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_every_case(self):
        for case in CASES:
            with self.subTest(case=case):
                result = subprocess.run([str(self.exe), case], capture_output=True, text=True, timeout=60)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
