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

"""Compile muse_lcd_bands.c's tearing-effect timing (te_meets) on the host and
check it against the CO5300's measured scan: 16.8 ms refresh, 0.6 ms blanking,
466 rows."""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "components/muse/boards/muse_lcd_bands.c"


def function(source, name):
    match = re.search(r"^static [^\n(]*\b" + name + r"\([^)]*\)\n\{", source, re.M)
    brace = source.index("{", match.start())
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[match.start():end]


HARNESS = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
static int s_rows = 466;
%s
int main(int argc, char **argv)
{
    /* t0 w y1 y2 fall period scan, in microseconds and rows */
    long long a[7];
    for (int i = 0; i < 7; i++) a[i] = atoll(argv[i + 1]);
    printf("%%d\n", te_meets(a[0], a[1], (int)a[2], (int)a[3], a[4], a[5], a[6]));
    return 0;
}
'''

PERIOD, SCAN = 16800, 16200   # the CO5300 on the Waveshare 1.75C, as logged


class TearingEffectTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        src = Path(cls.tmp.name) / "te.c"
        src.write_text(HARNESS % function(SOURCE.read_text(), "te_meets"))
        cls.exe = Path(cls.tmp.name) / "te"
        subprocess.run(["cc", "-std=c11", "-Wall", "-Werror", "-o", str(cls.exe), str(src)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def meets(self, t0, w, y1, y2, fall=100000):
        out = subprocess.run([str(self.exe)] + [str(v) for v in (fall + t0, w, y1, y2, fall, PERIOD, SCAN)],
                             check=True, capture_output=True, text=True).stdout
        return out.strip() == "1"

    def test_whole_screen_slower_than_the_scan(self):
        # A 26.4 ms write stays behind the scan that just started and ahead of the
        # next one only if it starts within about 6 ms of the scan's start.
        for t in (0, 2000, 5000):
            self.assertFalse(self.meets(t, 26400, 0, 466), t)
        for t in (7000, 10000, 16000):
            self.assertTrue(self.meets(t, 26400, 0, 466), t)

    def test_whole_screen_faster_than_the_scan(self):
        # A 5 ms write overtakes a scan it starts behind, so it has to start late
        # in the scan, below which nothing is left for it to catch.
        self.assertTrue(self.meets(1000, 5000, 0, 466))
        self.assertFalse(self.meets(13000, 5000, 0, 466))

    def test_small_band(self):
        # Rows 100-200 are scanned 3.5-7 ms into the refresh: a 2 ms write meets
        # the scan only around then.
        self.assertFalse(self.meets(0, 2000, 100, 200))
        self.assertTrue(self.meets(4000, 2000, 100, 200))
        self.assertFalse(self.meets(9000, 2000, 100, 200))

    def test_scans_after_the_last_one(self):
        # The next refresh's scan counts too: the same band, one period later.
        self.assertTrue(self.meets(PERIOD + 4000, 2000, 100, 200))


RULE_HARNESS = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
static int s_rows = 466;
static const char *s_te_glass = "host";
static int64_t s_now, s_fall;
static int64_t esp_timer_get_time(void) { return s_now; }
static void wait_until_us(int64_t t) { if (t > s_now) s_now = t; }
static void esp_rom_delay_us(uint32_t us) { s_now += us; }
static bool te_now(int64_t *fall, int64_t *p, int64_t *scan) { *fall = s_fall; *p = 16800; *scan = 16200; return true; }
%s
%s
%s
int main(int argc, char **argv)
{
    /* y n w px now fall; then each actual write time to check */
    int y = atoi(argv[1]), n = atoi(argv[2]);
    int64_t w = atoll(argv[3]), px = atoll(argv[4]);
    s_now = atoll(argv[5]), s_fall = atoll(argv[6]);
    bool ok = start_behind(y, n, w, px) >= 0;
    int meets = 0;
    for (int i = 7; i < argc; i++) meets += te_meets(s_now, atoll(argv[i]), y, y + n, s_fall, 16800, 16200);
    printf("%%d %%lld %%d\n", ok, (long long)s_now, meets);
    return 0;
}
'''


class StartBehindTest(unittest.TestCase):
    """A board with a measured phase (the StopWatch's CO5300, its OLED_TE on G38): each LVGL band starts behind the
    scan at its own first row, and its write meets no scan for any write time from the wire's own pace to its
    estimate +15 %, wherever in the period the band comes."""

    @classmethod
    def setUpClass(cls):
        src = SOURCE.read_text()
        defines = "\n".join(re.findall(r"^#define (?:TE_BEHIND_MIN_US|TE_MARGIN_US|TE_NEXT_GAP_US|TE_WAIT_MAX_US|LCD_WIRE_FLOOR_NS_PX) .*$",
                                       src, re.M))
        body = RULE_HARNESS % (defines, function(src, "te_meets"), function(src, "start_behind"))
        cls.tmp = tempfile.TemporaryDirectory()
        c = Path(cls.tmp.name, "rule.c")
        c.write_text(body)
        cls.exe = Path(cls.tmp.name, "rule")
        subprocess.run(["cc", "-std=c11", "-Wall", "-Werror", "-Wno-unused-function", "-o", str(cls.exe), str(c)],
                       check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_every_band_clear_of_the_scan_wherever_it_comes(self):
        fall = 1000000
        for y, n in ((0, 118), (118, 118), (236, 118), (354, 112)):
            px = 466 * n
            w = 5500 * n // 118
            writes = [px * 50 // 1000, w * 85 // 100, w, w * 115 // 100]
            for now in range(fall, fall + 16800, 400):
                out = subprocess.run([str(self.exe), str(y), str(n), str(w), str(px), str(now), str(fall)] +
                                     [str(x) for x in writes], capture_output=True, text=True, check=True).stdout
                ok, start, meets = (int(v) for v in out.split())
                self.assertEqual((ok, meets), (1, 0), (y, n, now, start))

    def test_the_stopwatch_wires_its_tearing_line(self):
        board = (ROOT / "components/muse/boards/board_m5stack_stopwatch.c").read_text()
        self.assertIn("#define LCD_TE GPIO_NUM_38", board)
        self.assertIn("{ 0x35, (uint8_t[]){ 0x00 }, 1, 0 },", board)
        self.assertLess(board.index("muse_lcd_bands_set_te_phase(300,"), board.index("muse_lcd_bands_set_te(LCD_TE);"))



TURN_HARNESS = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define LCD_TE 38
#define CONFIG_MUSE_BOARD_M5STACK_STOPWATCH 1
static int s_rows = 466;
static int s_te_lead;
static const char *s_te_glass;
static bool s_te_on;
static int s_te_gpio = -1;
static int64_t s_now = 1000000;
static int64_t esp_timer_get_time(void) { return s_now; }
static void wait_until_us(int64_t t) { if (t > s_now) s_now = t; }
static void esp_rom_delay_us(uint32_t us) { s_now += us; }
static bool te_now(int64_t *fall, int64_t *p, int64_t *scan) { *fall = 1000000; *p = 16800; *scan = 16200; return s_te_on; }
void muse_lcd_bands_set_te(int gpio) { s_te_gpio = gpio; s_te_on = true; }   /* the line, without its interrupt */
%s
%s
%s
%s
int main(int argc, char **argv)
{
    (void)argc;
    te_start(atoi(argv[1]));
    /* the top band: 118 rows of 466 px, about 5.5 ms on the wire */
    printf("%%d %%d %%d\n", s_te_on, s_te_gpio, start_behind(0, 118, 5500, 466 * 118));
    return 0;
}
'''


class TurnedScreenTest(unittest.TestCase):
    """The StopWatch's bands are timed by the picture's rows, but MADCTL turns only the writes: a screen turned in
    Settings > Display > Rotation keeps no tearing line and no start rule, so no band waits on the wrong scan; upright
    keeps both. set_rotation starts it for the turn it applied (test_stopwatch_rotation runs that path)."""

    @classmethod
    def setUpClass(cls):
        src = SOURCE.read_text()
        board = (ROOT / "components/muse/boards/board_m5stack_stopwatch.c").read_text()
        defines = "\n".join(re.findall(r"^#define (?:TE_BEHIND_MIN_US|TE_MARGIN_US|TE_NEXT_GAP_US|TE_WAIT_MAX_US|"
                                       r"LCD_WIRE_FLOOR_NS_PX) .*$", src, re.M))
        phase = re.search(r"^void muse_lcd_bands_set_te_phase\([^)]*\)\n\{.*?^\}", src, re.M | re.S).group(0)
        body = TURN_HARNESS % (defines, phase, function(src, "start_behind"), function(board, "te_start"))
        cls.tmp = tempfile.TemporaryDirectory()
        c = Path(cls.tmp.name, "turn.c")
        c.write_text(body)
        cls.exe = Path(cls.tmp.name, "turn")
        subprocess.run(["cc", "-std=c11", "-Wall", "-Werror", "-Wno-unused-function", "-o", str(cls.exe), str(c)],
                       check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def te_after(self, quarter_turns):
        out = subprocess.run([str(self.exe), str(quarter_turns)], capture_output=True, text=True, check=True).stdout
        on, gpio, start = (int(v) for v in out.split())
        return on, gpio, start

    def test_upright_times_each_band_behind_the_scan(self):
        on, gpio, start = self.te_after(0)
        self.assertEqual((on, gpio), (1, 38))
        self.assertGreaterEqual(start, 0)

    def test_a_turned_screen_has_no_tearing_line_or_start_rule(self):
        for quarter_turns in (1, 2, 3):
            self.assertEqual(self.te_after(quarter_turns), (0, -1, -1), quarter_turns)

    def test_the_board_starts_it_with_the_turn_it_applied(self):
        board = (ROOT / "components/muse/boards/board_m5stack_stopwatch.c").read_text()
        turn = function(board, "set_rotation")
        self.assertIn("te_start(quarter_turns);", turn)
        self.assertIn("te_start(0);", turn)   # a failed turn stays upright
        self.assertNotIn("te_start", function(board, "display_start"))


RESTART_HARNESS = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define IRAM_ATTR
#define pdMS_TO_TICKS(ms) (ms)
#define PERIOD 16800
#define BLANK 600
static int64_t s_now, s_late, s_gap_us;
static int s_level, s_missed = -1, s_next;
static void on_te(void *arg);
/* The tearing line from t = 1 s, a pulse every refresh: with s_gap_us it stops after ten (the panel asleep or its
 * rail off) and starts again that much later; pulse s_missed never reaches the interrupt (the panel still scans).
 * Edge e: pulse e / 2, rising if even. */
static int64_t restart_at(void) { return 1000000 + 9 * PERIOD + s_gap_us; }
static int64_t rise_of(int k) { return s_gap_us && k >= 10 ? restart_at() + (int64_t)(k - 10) * PERIOD : 1000000 + (int64_t)k * PERIOD; }
/* Time moves on to `to`, every edge up to then through on_te as the interrupt would take it. */
static void advance(int64_t to)
{
    for (; s_next < 120 && rise_of(s_next / 2) + (s_next & 1 ? BLANK : 0) <= to; s_next++) {
        if (s_next / 2 == s_missed) continue;
        s_now = rise_of(s_next / 2) + (s_next & 1 ? BLANK : 0);
        s_level = !(s_next & 1);
        on_te(NULL);
    }
    if (to > s_now) s_now = to;
}
static int64_t esp_timer_get_time(void) { return s_now; }
static int gpio_get_level(int gpio) { (void)gpio; return s_level; }
/* A task's wait: its ticks, then however late the scheduler wakes it (s_late, once); the line goes on meanwhile. */
static int s_late_every;   /* every wait woken late, not only the first */
static void vTaskDelay(int64_t ticks) { advance(s_now + ticks * 1000 + s_late); if (!s_late_every) s_late = 0; }
static void esp_rom_delay_us(uint32_t us) { advance(s_now + us); }
static bool s_te_on = true;
static int s_te_gpio = 38;
static int s_rows = 466;
static int s_te_lead;
static const char *s_te_glass;
@STATE@
@TYPES@
@DEFINES@
@FUNCTIONS@
/* The real scan: the pulse's falling edge less the lead, every refresh whether or not the interrupt saw it. */
static int64_t real_fall(int64_t t)
{
    int64_t f = 0;
    for (int k = 0; k < 60 && rise_of(k) + BLANK - s_te_lead <= t; k++) f = rise_of(k) + BLANK - s_te_lead;
    return f;
}
int main(int argc, char **argv)
{
    /* mode (phase: the StopWatch's start rule; plain: no phase, te_hold), gap, missed pulse, y, n, w, px, late, step:
     * a band submitted every `step` us over two refreshes from just before the line starts again (gap), from the
     * missed pulse, or (neither) from the sixth pulse */
    const char *mode = argv[1];
    s_gap_us = atoll(argv[2]);
    int missed = atoi(argv[3]), y = atoi(argv[4]), n = atoi(argv[5]);
    int64_t w = atoll(argv[6]), px = atoll(argv[7]), late = atoll(argv[8]), step = atoll(argv[9]);
    s_late_every = argc > 10 && atoi(argv[10]);
    s_te_lead = strcmp(mode, "phase") ? 0 : 300;
    s_te_glass = strcmp(mode, "phase") ? NULL : "host";
    int64_t first = s_gap_us ? restart_at() - 2000 : missed >= 0 ? rise_of(missed) : rise_of(5), worst = 0, meets = 0, held = 0;
    for (int64_t t = first; t < first + 2 * PERIOD; t += step) {
        @RESET@
        s_next = 0, s_now = 0, s_missed = missed;
        advance(t);
        te_stats_t st;
        memset(&st, 0, sizeof(st));
        s_late = late;
        int64_t f0, p0, scan0;
        bool timed = te_now(&f0, &p0, &scan0);
        int r = start_behind(y, n, w, px);
        if (r < 0) te_hold(&st, y, y + n, w, 50);
        held += r > 0;
        if (s_now - t > worst) worst = s_now - t;
        /* a band the timing placed, against the scan as the panel really runs it */
        if (timed) {
            int64_t writes[] = { px * 50 / 1000, w * 85 / 100, w, w * 115 / 100 };
            for (int i = 0; i < 4; i++) meets += te_meets(s_now, writes[i], y, y + n, real_fall(s_now), PERIOD, PERIOD - BLANK);
        }
    }
    printf("%lld %lld %lld\n", (long long)worst, (long long)meets, (long long)held);
    return 0;
}
"""


class LineRestartTest(unittest.TestCase):
    """The real on_te, te_now, start_behind and te_hold against a tearing line that stops and starts again, misses a
    pulse, or wakes its task late: no band waits out the dark, and a band the timing places never meets the scan, on
    the StopWatch's start rule and on a board without a measured phase (the Waveshare 1.75C, the ESP-Mosaico)."""

    @classmethod
    def setUpClass(cls):
        src = SOURCE.read_text()
        state = re.search(r"^static volatile int64_t s_te_rise[^;]*;$", src, re.M).group(0)
        names = re.findall(r"s_te_\w+", state)
        types = re.search(r"^typedef struct \{[^}]*\} te_stats_t;$", src, re.M).group(0)
        defines = "\n".join(re.findall(r"^#define (?:TE_\w+|LCD_WIRE_FLOOR_NS_PX) .*$", src, re.M))
        fns = "\n".join(function(src, name) for name in
                        ("te_meets", "te_now", "on_te", "wait_until_us", "start_behind", "te_hold"))
        body = (RESTART_HARNESS.replace("@STATE@", state).replace("@TYPES@", types).replace("@DEFINES@", defines)
                .replace("@FUNCTIONS@", fns).replace("@RESET@", " ".join(f"{n} = 0;" for n in names)))
        cls.tmp = tempfile.TemporaryDirectory()
        c = Path(cls.tmp.name, "restart.c")
        c.write_text(body)
        cls.exe = Path(cls.tmp.name, "restart")
        subprocess.run(["cc", "-std=c11", "-Wall", "-Werror", "-Wno-unused-function", "-o", str(cls.exe), str(c)],
                       check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_bands(self, mode, y, n, gap=0, missed=-1, late=0, step=200, every=0):
        w, px = 5500 * n // 118, 466 * n
        out = subprocess.run([str(self.exe), mode, str(gap), str(missed), str(y), str(n), str(w), str(px), str(late),
                              str(step), str(every)], capture_output=True, text=True, check=True).stdout
        worst, meets, held = (int(v) for v in out.split())
        return worst, meets, held

    BANDS = ((0, 118), (118, 118), (236, 118), (354, 112))

    def test_no_band_waits_out_the_dark_after_a_wake(self):
        for gap in (200000, 10000000, 600000000):           # 0.2 s, 10 s and 10 min dark
            for mode in ("phase", "plain"):
                for y, n in self.BANDS:
                    worst, meets, _ = self.run_bands(mode, y, n, gap=gap)
                    self.assertLess(worst, 3 * 16800, (mode, gap, y, n, worst))
                    if mode == "phase":
                        self.assertEqual(meets, 0, (gap, y, n))

    def test_a_band_woken_late_still_misses_the_scan(self):
        for late in (0, 5000, 12000, 14000, 16000):
            for y, n in self.BANDS:
                _, meets, held = self.run_bands("phase", y, n, late=late, step=400)
                self.assertEqual(meets, 0, (late, y, n))
                self.assertGreater(held, 0, (late, y, n))   # the log's "held for the scan" counts these waits too

    def test_a_band_woken_late_every_time_still_misses_the_scan(self):
        # Every sleep woken 3-16 ms late: after two late wakes the last wait spins, so the band still goes inside its
        # window (#666 sent it at once after three: up to 156 meets at 16 ms).
        for late in (3000, 9000, 12000, 14000, 16000):
            for y, n in self.BANDS:
                _, meets, _ = self.run_bands("phase", y, n, late=late, step=400, every=1)
                self.assertEqual(meets, 0, (late, y, n))

    def test_a_missed_pulse_never_times_a_band_by_a_wrong_period(self):
        for late in (0, 5600, 12000):
            for y, n in self.BANDS:
                worst, meets, _ = self.run_bands("phase", y, n, missed=20, late=late)
                self.assertEqual(meets, 0, (late, y, n))
                self.assertLess(worst, 3 * 16800, (late, y, n, worst))


if __name__ == "__main__":
    unittest.main()
