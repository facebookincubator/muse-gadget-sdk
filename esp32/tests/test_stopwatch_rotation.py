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

"""The StopWatch's Settings > Display > Rotation: board_m5stack_stopwatch.c's ROTATIONS, turn_hint and turn_keys
compiled as they are. At each row every key's rim hint and name are where the turned watch has the key, in both key
layouts (yellow or blue talks), and the simulator's StopWatch, which the rim-icon layout check runs on
(simulator/tests/rim_hints_harness.c), turns its hints and names the same way. set_rotation, with the panel's
writes failing one at a time: nothing turns unless they all go through, and the panel is set upright again."""

from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
BOARD = ROOT / "components/muse/boards/board_m5stack_stopwatch.c"
SIM = ROOT / "simulator/src/sim_board.c"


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
typedef int lv_align_t;
#define LV_ALIGN_CENTER 9
typedef struct { lv_align_t align; int16_t x, y; } muse_button_hint_t;
typedef struct {
    const char *talk_button, *speaker_button, *power_button;
    muse_button_hint_t talk_hint, speaker_hint, power_hint;
} muse_board_t;
#define YELLOW_TALKS @YELLOW@
@DEFINES@
static muse_board_t s_board = { @INIT@ };
static muse_button_hint_t s_hints[3];
static bool s_hints_saved;
@ROTATIONS@
@TURN_HINT@
@KEY_NAMES@
@TURN_KEYS@
@SIM_TURN_HINT@
int main(void)
{
    for (int q = 0; q < 4; q++) {
        turn_keys(q, ROTATIONS[q].geom);
        const muse_button_hint_t *h[3] = { &s_board.talk_hint, &s_board.speaker_hint, &s_board.power_hint };
        const char *n[3] = { s_board.talk_button, s_board.speaker_button, s_board.power_button };
        for (int k = 0; k < 3; k++) {
            muse_button_hint_t sim = sim_turn_hint(s_hints[k], ROTATIONS[q].geom);
            printf("%d %d %d %d %d %d %d %s\n", q, ROTATIONS[q].geom, k, h[k]->x, h[k]->y, sim.x, sim.y, n[k]);
        }
    }
    return 0;
}
'''


def layout(board, yellow):
    """The s_board initializer's key names and hints for one side of #if YELLOW_TALKS: talk, speaker, power."""
    block = re.search(r"^#if YELLOW_TALKS\n(.*?)^#else\n(.*?)^#endif", board, re.M | re.S).group(1 if yellow else 2)
    init = board[board.index("static muse_board_t s_board = {"):]
    init = init[:init.index("\n};")]

    def hint(text, field):
        x, y = re.search(r"\." + field + r" = \{ LV_ALIGN_CENTER, (-?\d+), (-?\d+) \}", text).groups()
        return int(x), int(y)

    def name(text, field):
        return re.search(r"\." + field + r' = "([^"]+)"', text).group(1)

    return ([name(block, "talk_button"), name(block, "speaker_button"), name(init, "power_button")],
            [hint(block, "talk_hint"), hint(block, "speaker_hint"), hint(init, "power_hint")])


def clockwise(x, y, q):
    """(x, y) on the screen (y down) turned q quarters clockwise, as the watch carries its keys round."""
    for _ in range(q):
        x, y = -y, x
    return x, y


class StopWatchRotationTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        board, sim = BOARD.read_text(), SIM.read_text()
        defines = "\n".join(re.findall(r"^#define (?:LCD_RES|LCD_GAP_X|LCD_MEM) .*$", board, re.M))
        rotations = re.search(r"^static const struct \{.*?\} ROTATIONS\[4\] = \{.*?^\};", board, re.M | re.S).group(0)
        table = r"^static const char \*const KEY_NAMES\[4\]\[3\] = \{.*?^\};"
        key_names = re.search(table, board, re.M | re.S).group(0)
        sim_turn = function(sim, "turn_hint").replace("turn_hint(", "sim_turn_hint(", 1)
        cls.tmp = tempfile.TemporaryDirectory()
        cls.runs = {}
        for yellow in (True, False):
            names, hints = layout(board, yellow)
            init = ", ".join([f'"{n}"' for n in names] + [f"{{ LV_ALIGN_CENTER, {x}, {y} }}" for x, y in hints])
            body = (HARNESS.replace("@YELLOW@", "1" if yellow else "0").replace("@DEFINES@", defines)
                    .replace("@INIT@", init).replace("@ROTATIONS@", rotations)
                    .replace("@TURN_HINT@", function(board, "turn_hint")).replace("@KEY_NAMES@", key_names)
                    .replace("@TURN_KEYS@", function(board, "turn_keys")).replace("@SIM_TURN_HINT@", sim_turn))
            c = Path(cls.tmp.name, f"turn{int(yellow)}.c")
            c.write_text(body)
            exe = Path(cls.tmp.name, f"turn{int(yellow)}")
            subprocess.run(["cc", "-std=c11", "-Wall", "-Werror", *sanitizer_flags(), "-o", str(exe), str(c)],
                           check=True)
            out = subprocess.run([str(exe)], capture_output=True, text=True, check=True).stdout
            rows = [line.split(" ", 7) for line in out.splitlines()]
            cls.runs[yellow] = (names, hints, [(*map(int, r[:7]), r[7]) for r in rows])

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_each_key_turns_round_with_the_watch(self):
        for yellow, (names, hints, rows) in self.runs.items():
            self.assertEqual(len(rows), 12)
            for q, _, k, x, y, _, _, name in rows:
                self.assertEqual((x, y), clockwise(*hints[k], q), (yellow, q, k))
                colour = names[k].split()[0]   # the key's colour stays with it
                self.assertTrue(name.startswith(colour + " "), (yellow, q, k, name))
                where = ("top" if y < 0 else "bottom") + "-" + ("left" if x < 0 else "right")
                self.assertEqual(name, f"{colour} {where}", (yellow, q, k))
                if q == 0:
                    self.assertEqual(name, names[k])

    def test_the_picture_turns_back_the_other_way(self):
        for q, geom, *_ in self.runs[True][2]:
            self.assertEqual(geom, (4 - q) % 4)
        self.assertIn("const int geom = (4 - quarter_turns) & 3;", function(SIM.read_text(), "sim_set_rotation"))

    def test_the_simulator_turns_its_hints_as_the_board_does(self):
        for yellow, (_, _, rows) in self.runs.items():
            for q, _, k, x, y, sim_x, sim_y, _ in rows:
                self.assertEqual((sim_x, sim_y), (x, y), (yellow, q, k))
        sim = SIM.read_text()
        stopwatch = sim[sim.index('!strcmp(which, "stopwatch")'):sim.index('!strcmp(which, "w175")')]
        _, hints = layout(BOARD.read_text(), True)
        for field, (x, y) in zip(("talk_hint", "speaker_hint", "power_hint"), hints):
            self.assertIn(f"s_board.{field} = (muse_button_hint_t){{ LV_ALIGN_CENTER, {x}, {y} }};", stopwatch)
        self.assertIn("s_board.set_rotation = sim_set_rotation;", stopwatch)

    def test_the_ui_turns_the_screen_under_the_display_lock(self):
        start = (ROOT / "components/muse/muse_ui.c").read_text()
        start = start[start.index("esp_err_t muse_ui_start(void)"):]
        lock = start.index("muse_board->display_lock(-1);")
        self.assertLess(lock, start.index("muse_board->set_rotation(muse_settings_rotation())"))
        self.assertLess(lock, start.index("place_rim_hints();"))

    def test_the_simulator_names_the_keys_as_the_board_does(self):
        table = r"^static const char \*const KEY_NAMES\[4\]\[3\] = \{.*?^\};"
        board = re.search(table, BOARD.read_text(), re.M | re.S).group(0)
        sim = re.search(table, SIM.read_text(), re.M | re.S).group(0)
        self.assertEqual(sim, board)
        turn = function(SIM.read_text(), "sim_set_rotation")
        for field, i in (("talk_button", 0), ("speaker_button", 1), ("power_button", 2)):   # yellow talks
            self.assertIn(f"s_board.{field} = KEY_NAMES[quarter_turns & 3][{i}];", turn)


TURN_HARNESS = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef int lv_align_t;
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define LV_ALIGN_CENTER 9
#define CONFIG_CAPABILITIES_REGISTRY 1
#define CONFIG_MUSE_BOARD_M5STACK_STOPWATCH 1
#define LCD_TE 38
#define YELLOW_TALKS 1
#define TAG "board"
static char s_log[512];   /* each line logged, "; " between */
#define LOG_LINE(...) snprintf(s_log + strlen(s_log), sizeof(s_log) - strlen(s_log), "%s", s_log[0] ? "; " : ""), \
                      snprintf(s_log + strlen(s_log), sizeof(s_log) - strlen(s_log), __VA_ARGS__)
#define ESP_LOGI(tag, ...) LOG_LINE(__VA_ARGS__)
#define ESP_LOGW(tag, ...) LOG_LINE(__VA_ARGS__)
#define ESP_LOGE(tag, ...) LOG_LINE(__VA_ARGS__)
static const char *esp_err_to_name(esp_err_t e) { return e ? "ESP_FAIL" : "ESP_OK"; }
typedef struct { lv_align_t align; int16_t x, y; } muse_button_hint_t;
typedef struct {
    const char *talk_button, *speaker_button, *power_button;
    muse_button_hint_t talk_hint, speaker_hint, power_hint;
} muse_board_t;
static muse_board_t s_board = { "yellow top-left", "blue top-right", "red bottom-left",
                                { LV_ALIGN_CENTER, -144, -110 }, { LV_ALIGN_CENTER, 144, -110 },
                                { LV_ALIGN_CENTER, -134, 134 } };
static muse_button_hint_t s_hints[3];
static bool s_hints_saved;
typedef void *esp_lcd_panel_handle_t;
static esp_lcd_panel_handle_t s_panel = (void *)1;
/* The panel's writes in order; write n (from 1) fails where bit n of s_fail is set. What the panel ends up with. */
static int s_writes, s_fail, s_swap = -1, s_mx = -1, s_my = -1, s_gx = -1, s_gy = -1, s_band_gx = -1, s_band_gy = -1;
static int s_frames, s_te;
static esp_err_t write_result(void) { return s_fail >> ++s_writes & 1 ? -1 : ESP_OK; }
static esp_err_t esp_lcd_panel_swap_xy(esp_lcd_panel_handle_t p, bool swap)
{
    (void)p;
    esp_err_t r = write_result();
    if (!r) s_swap = swap;
    return r;
}
static esp_err_t esp_lcd_panel_mirror(esp_lcd_panel_handle_t p, bool x, bool y)
{
    (void)p;
    esp_err_t r = write_result();
    if (!r) s_mx = x, s_my = y;
    return r;
}
static esp_err_t esp_lcd_panel_set_gap(esp_lcd_panel_handle_t p, int x, int y)
{
    (void)p;
    esp_err_t r = write_result();
    if (!r) s_gx = x, s_gy = y;
    return r;
}
static int s_skip;   /* the bands' wire never went idle: they skip the job */
static void muse_lcd_bands_run(void (*fn)(void *), void *arg) { if (!s_skip) fn(arg); }
static void muse_lcd_bands_set_gap(int x, int y) { s_band_gx = x; s_band_gy = y; }
static void muse_lcd_bands_set_te_phase(int lead, const char *glass) { (void)lead; (void)glass; }
static void muse_lcd_bands_set_te(int gpio) { (void)gpio; s_te++; }
static bool bmi270_device_set_frame(const uint8_t a[3], const int8_t s[3])
{
    (void)a;
    (void)s;
    s_frames++;
    return true;
}
@DEFINES@
static int s_geom;
@IMU@
@ROTATIONS@
@JOB@
@FUNCTIONS@
int main(int argc, char **argv)
{
    s_fail = atoi(argv[2]);
    s_skip = argc > 3 && atoi(argv[3]);
    bool turned = set_rotation(atoi(argv[1]));
    printf("%d %d %d %d %d %d %d %d %d %d %d %d %d %s|%s\n", turned, s_geom, s_board.talk_hint.x, s_board.talk_hint.y,
           s_frames, s_te, s_swap, s_mx, s_my, s_gx, s_gy, s_band_gx, s_band_gy, s_board.talk_button, s_log);
    return 0;
}
'''


class SetRotationTest(unittest.TestCase):
    """set_rotation with the panel's three writes (swap, mirror, gap) failing one at a time, and with a write setting it
    upright again failing too. True exactly when it turned."""

    @classmethod
    def setUpClass(cls):
        board = BOARD.read_text()
        defines = "\n".join(re.findall(r"^#define (?:LCD_RES|LCD_GAP_X|LCD_MEM) .*$", board, re.M))
        imu = "\n".join(re.findall(r"^static const (?:uint8_t IMU_AXIS|int8_t IMU_SIGN)\[3\] = .*$", board, re.M))
        imu += "\n" + function(board, "imu_follow_turn")
        rotations = re.search(r"^static const struct \{.*?\} ROTATIONS\[4\] = \{.*?^\};", board, re.M | re.S).group(0)
        job = re.search(r"^typedef struct \{\n    int q;.*?\} turn_job_t;", board, re.M | re.S).group(0)
        table = r"^static const char \*const KEY_NAMES\[4\]\[3\] = \{.*?^\};"
        key_names = re.search(table, board, re.M | re.S).group(0)
        fns = "\n".join([function(board, "apply_rotation"), function(board, "turn_hint"), key_names,
                         function(board, "turn_keys"), function(board, "te_start"), function(board, "set_rotation")])
        body = (TURN_HARNESS.replace("@DEFINES@", defines).replace("@IMU@", imu).replace("@ROTATIONS@", rotations)
                .replace("@JOB@", job).replace("@FUNCTIONS@", fns))
        cls.tmp = tempfile.TemporaryDirectory()
        c = Path(cls.tmp.name, "set_rotation.c")
        c.write_text(body)
        cls.exe = Path(cls.tmp.name, "set_rotation")
        subprocess.run(["cc", "-std=c11", "-Wall", "-Werror", "-Wno-unused-function", *sanitizer_flags(), "-o",
                        str(cls.exe), str(c)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def turn(self, q, *failing, skipped=False):
        mask = sum(1 << n for n in failing)
        out = subprocess.run([str(self.exe), str(q), str(mask), str(int(skipped))], capture_output=True, text=True,
                             check=True).stdout
        numbers, log = out.rstrip("\n").split("|", 1)
        turned, *values, name = numbers.split(" ", 13)
        self.assertEqual(int(turned), not failing and not skipped)
        return [int(v) for v in values], name, log

    def test_every_write_through_turns_everything(self):
        values, name, log = self.turn(1)
        geom, x, y, frames, te, swap, mx, my, gx, gy, bgx, bgy = values
        self.assertEqual((geom, x, y, frames, te), (3, 110, -144, 1, 0))   # turned, the IMU's frame too; no TE
        self.assertEqual((swap, mx, my, gx, gy, bgx, bgy), (1, 0, 1, 0, 8, 0, 8))
        self.assertEqual((name, log), ("yellow top-right", "screen turned 90 degrees"))

    def test_a_failed_write_turns_nothing_and_sets_the_panel_upright(self):
        for fail in (1, 2, 3):
            values, name, log = self.turn(1, fail)   # writes 4-6 set it upright again
            geom, x, y, frames, te, swap, mx, my, gx, gy, bgx, bgy = values
            self.assertEqual((geom, x, y, frames, te), (0, -144, -110, 0, 1), fail)   # upright, TE timed as upright
            self.assertEqual((swap, mx, my, gx, gy), (0, 0, 0, 6, 0), fail)
            self.assertEqual((bgx, bgy), (-1, -1), fail)   # the bands keep their upright gap
            self.assertEqual(name, "yellow top-left", fail)
            self.assertEqual(log, "screen not turned 90 degrees: ESP_FAIL", fail)

    def test_a_failed_write_back_is_logged_and_the_others_still_tried(self):
        for back in (2, 3, 4):   # the swap fails, then one of the writes setting it upright again
            values, name, log = self.turn(1, 1, back)
            geom, x, y, frames, te, swap, mx, my, gx, gy, bgx, bgy = values
            self.assertEqual((geom, x, y, frames, te, name), (0, -144, -110, 0, 1, "yellow top-left"), back)
            want = (-1 if back == 2 else 0, (-1, -1) if back == 3 else (0, 0), (-1, -1) if back == 4 else (6, 0))
            self.assertEqual((swap, (mx, my), (gx, gy)), want, back)
            self.assertEqual(log, "screen not turned 90 degrees: ESP_FAIL; screen not set upright again either, the "
                                  "picture may be partly turned: ESP_FAIL", back)

    def test_a_turn_the_bands_skipped_turns_nothing(self):
        values, name, log = self.turn(1, skipped=True)   # no panel write ran
        geom, x, y, frames, te, swap, mx, my, gx, gy, bgx, bgy = values
        self.assertEqual((geom, x, y, frames, te, name), (0, -144, -110, 0, 1, "yellow top-left"))
        self.assertEqual((swap, mx, my, gx, gy, bgx, bgy), (-1, -1, -1, -1, -1, -1, -1))
        self.assertEqual(log, "screen not turned 90 degrees: ESP_FAIL")

    def test_upright_times_bands_and_logs_no_turn(self):
        values, name, log = self.turn(0)
        self.assertEqual(values[:5], [0, -144, -110, 1, 1])
        self.assertEqual((name, log), ("yellow top-left", ""))


if __name__ == "__main__":
    unittest.main()
