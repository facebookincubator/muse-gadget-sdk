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

"""Muse's plans for Stack-Chan's head and LEDs (boards/stackchan_moves.c),
compiled on the host as the board builds them: the queue and its start
times, a look waiting out the hold before it, late steps, a move during the
blend back, cancelling, any moves staying inside the servos' window, and the
light's steps."""

import os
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
BOARDS = ROOT / "components/muse/boards"

HARNESS = r"""
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "stackchan_moves.h"

/* board_m5stack_stackchan.c's window */
static const sc_window_t WIN = { .yaw = { 200, 460, 720 }, .pitch = { 636, 690, 880 } };
#define MS 1000LL

static sc_head_plan_t p;
static int y, q;

static bool step(int64_t t_ms, int auto_yaw, int auto_pitch) {
    return sc_head_step(&p, t_ms * MS, 460, 690, auto_yaw, auto_pitch, &y, &q);
}
static sc_move_t look(int yaw, int pitch, int move_ms, int hold_ms) {
    return (sc_move_t){ .kind = SC_MOVE_LOOK, .yaw = yaw, .pitch = pitch, .move_ms = move_ms, .hold_ms = hold_ms };
}
static sc_move_t gesture(sc_move_kind_t kind, int count) {
    return (sc_move_t){ .kind = kind, .count = count };
}
static bool inside(void) {
    return y >= WIN.yaw.min && y <= WIN.yaw.max && q >= WIN.pitch.min && q <= WIN.pitch.max;
}

/* Four wait behind the running one; a fifth is refused. A move's start: what runs and waits before it, holds
 * not counted. A look's goal past the window is clamped into it. */
static void queue_and_start_times(void) {
    sc_head_init(&p, &WIN);
    int starts;
    assert(sc_head_push(&p, look(0, 2000, 500, 5000), 0, &starts) && starts == 0);
    assert(sc_head_push(&p, gesture(SC_MOVE_NOD, 2), 0, &starts) && starts == 500);
    assert(sc_head_push(&p, gesture(SC_MOVE_SHAKE, 1), 0, &starts) && starts == 500 + 1400);
    assert(sc_head_push(&p, gesture(SC_MOVE_LOOK_AROUND, 9), 0, &starts) && starts == 500 + 1400 + 900);
    assert(!sc_head_push(&p, gesture(SC_MOVE_NOD, 1), 0, &starts));
    assert(step(100, 460, 690));   /* the look starts at its first step: room for one more */
    assert(sc_head_push(&p, gesture(SC_MOVE_NOD, 1), 300 * MS, &starts));
    assert(starts == 300 + 1400 + 900 + 5 * 3600);   /* 300 ms of the look left; the sweep's 9 repeats as 5 */
    assert(step(600, 460, 690) && y == 200 && q == 880);   /* clamped: the corner of the window */
}

/* A look queued after another waits out its hold (its start says so); a gesture between them plays in the hold. */
static void a_look_waits_out_the_hold(void) {
    sc_head_init(&p, &WIN);
    int starts;
    assert(sc_head_push(&p, look(560, 720, 300, 2000), 0, &starts) && starts == 0);
    assert(sc_head_push(&p, gesture(SC_MOVE_NOD, 1), 0, &starts) && starts == 300);
    assert(sc_head_push(&p, look(360, 690, 400, 0), 0, &starts) && starts == 300 + 2000);
    assert(step(0, 460, 690) && step(300, 460, 690) && y == 560);
    assert(step(1000, 460, 690) && y == 560 && q == 720);   /* the nod is over, the hold goes on */
    assert(sc_head_push(&p, gesture(SC_MOVE_SHAKE, 1), 1000 * MS, &starts) && starts == 2300 + 400 - 1000);
    assert(step(2290, 460, 690) && y == 560 && q == 720);
    assert(step(2300, 460, 690) && y == 560);               /* the hold's end: the second look sets off */
    assert(step(2500, 460, 690) && y < 560 && y > 360);
    assert(step(2700, 460, 690) && y == 360 && q == 690);    /* there: the shake starts from it */
    assert(step(2925, 460, 690) && y > 360);
}

/* A hold counts from the step that reached the pose, however late that step was, and the start estimate counts it. */
static void estimates_and_late_steps(void) {
    int starts;
    sc_head_init(&p, &WIN);
    assert(sc_head_push(&p, look(550, 690, 400, 1000), 0, NULL));
    assert(step(0, 460, 690));
    assert(sc_head_push(&p, look(400, 690, 400, 0), 100 * MS, &starts) && starts == 300 + 1000);
    assert(step(700, 460, 690) && y == 550);   /* there 300 ms late: the hold runs from here */
    assert(step(1690, 460, 690) && y == 550);
    assert(step(1700, 460, 690) && y == 550 && step(1900, 460, 690) && y < 550);
    /* Behind a look already overdue, the estimate counts its hold from now. */
    sc_head_init(&p, &WIN);
    assert(sc_head_push(&p, look(550, 690, 400, 500), 0, NULL));
    assert(step(0, 460, 690));
    assert(sc_head_push(&p, look(400, 690, 400, 0), 600 * MS, &starts) && starts == 500);
}

/* A move queued while the head blends back starts from where the blend has it, not from the head's reading. */
static void a_move_during_the_blend(void) {
    sc_head_init(&p, &WIN);
    assert(sc_head_push(&p, look(300, 690, 200, 0), 0, NULL));
    assert(step(0, 460, 690));
    assert(step(200, 460, 690) && y == 300);
    assert(step(500, 460, 690) && y > 300 && y < 460);
    int blended = y;
    assert(sc_head_push(&p, look(600, 690, 400, 0), 500 * MS, NULL));
    assert(!sc_head_needs_pose(&p));
    assert(sc_head_step(&p, 540 * MS, 700, 800, 460, 690, &y, &q) && y == blended && q == 690);
}

/* Cancel lets go at once and drops what waits, a look's hold too: a gesture after it holds nothing. */
static void cancel(void) {
    sc_head_init(&p, &WIN);
    assert(sc_head_push(&p, gesture(SC_MOVE_NOD, 3), 0, NULL) && sc_head_push(&p, look(500, 700, 300, 1000), 0, NULL));
    assert(step(0, 460, 690) && step(500, 460, 690));
    sc_head_cancel(&p);
    assert(!sc_head_busy(&p) && !step(540, 460, 690) && !step(5000, 460, 690));
    sc_head_init(&p, &WIN);
    assert(sc_head_push(&p, look(500, 700, 300, 60000), 0, NULL));
    assert(step(0, 460, 690) && step(300, 460, 690) && step(1000, 460, 690) && y == 500);
    sc_head_cancel(&p);
    assert(sc_head_push(&p, gesture(SC_MOVE_NOD, 1), 2000 * MS, NULL));
    assert(step(2000, 500, 700) && step(2700, 500, 700));   /* the nod's end: the blend begins */
    assert(!step(2700 + SC_BLEND_MS, 500, 700));
    /* So does the plan letting go after its blend: the next gesture holds nothing either. */
    assert(sc_head_push(&p, gesture(SC_MOVE_NOD, 1), 4000 * MS, NULL));
    assert(step(4000, 500, 700) && step(4700, 500, 700) && !step(4700 + SC_BLEND_MS, 500, 700));
}

/* Any moves at any times: every pose inside the window. */
static void anything_stays_inside(void) {
    srand(7);
    for (int round = 0; round < 200; round++) {
        sc_head_init(&p, &WIN);
        int64_t t = 0;
        int head_y = 100 + rand() % 800, head_q = 500 + rand() % 500;
        for (int i = 0; i < 40; i++) {
            if (rand() % 3 == 0) {
                sc_move_t m = rand() % 2 ? look(rand() % 1200 - 100, rand() % 1200 - 100, rand() % 3000, rand() % 3000)
                                         : gesture((sc_move_kind_t)(1 + rand() % 3), rand() % 9 - 2);
                (void)sc_head_push(&p, m, t * MS, NULL);
            }
            if (rand() % 17 == 0) sc_head_cancel(&p);
            t += rand() % 400;
            if (sc_head_step(&p, t * MS, head_y, head_q, 200 + rand() % 520, 636 + rand() % 244, &y, &q)) {
                assert(inside());
            }
        }
    }
}

/* The light: its colour once, held, then its end once; 0 s ends it now; a redraw shows it again. */
static void light(void) {
    sc_light_t l;
    memset(&l, 0, sizeof(l));
    uint8_t rgb[3];
    assert(sc_light_step(&l, 0, rgb) == SC_LIGHT_NONE);
    sc_light_set(&l, 168, 0, 21, 400, 0);
    assert(sc_light_step(&l, 0, rgb) == SC_LIGHT_SHOW && rgb[0] == 168 && rgb[1] == 0 && rgb[2] == 21);
    assert(sc_light_step(&l, 100 * MS, rgb) == SC_LIGHT_HOLD);
    sc_light_redraw(&l);
    assert(sc_light_step(&l, 200 * MS, rgb) == SC_LIGHT_SHOW && sc_light_step(&l, 300 * MS, rgb) == SC_LIGHT_HOLD);
    assert(sc_light_step(&l, 400 * MS, rgb) == SC_LIGHT_END && sc_light_step(&l, 440 * MS, rgb) == SC_LIGHT_NONE);
    sc_light_redraw(&l);
    assert(sc_light_step(&l, 480 * MS, rgb) == SC_LIGHT_NONE);
    sc_light_set(&l, 1, 2, 3, 10000, 0);
    assert(sc_light_step(&l, 0, rgb) == SC_LIGHT_SHOW);
    sc_light_set(&l, 0, 0, 0, 0, 10 * MS);
    assert(sc_light_step(&l, 20 * MS, rgb) == SC_LIGHT_END && sc_light_step(&l, 30 * MS, rgb) == SC_LIGHT_NONE);
    sc_light_set(&l, 0, 0, 0, 0, 40 * MS);   /* nothing on: no end to report */
    sc_light_cancel(&l);
    assert(sc_light_step(&l, 50 * MS, rgb) == SC_LIGHT_NONE);
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "queue")) queue_and_start_times();
    else if (!strcmp(argv[1], "wait")) a_look_waits_out_the_hold();
    else if (!strcmp(argv[1], "estimates")) estimates_and_late_steps();
    else if (!strcmp(argv[1], "blend")) a_move_during_the_blend();
    else if (!strcmp(argv[1], "cancel")) cancel();
    else if (!strcmp(argv[1], "fuzz")) anything_stays_inside();
    else if (!strcmp(argv[1], "light")) light();
    else return 2;
    return 0;
}
"""


class StackChanMovesTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or not shutil.which(cc[0]):
            raise unittest.SkipTest("C compiler unavailable")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        out = Path(tmp.name)
        (out / "harness.c").write_text(HARNESS)
        cls.exe = out / "moves"
        subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-g", *sanitizer_flags(), "-I", str(BOARDS),
                        str(out / "harness.c"), str(BOARDS / "stackchan_moves.c"), "-o", str(cls.exe), "-lm"],
                       check=True)

    def run_case(self, case):
        result = subprocess.run([str(self.exe), case], capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_four_moves_wait_and_each_knows_when_it_starts(self):
        self.run_case("queue")

    def test_a_look_waits_out_the_hold_of_the_look_before_it(self):
        self.run_case("wait")

    def test_holds_count_from_the_pose_and_the_start_estimates_count_them(self):
        self.run_case("estimates")

    def test_a_move_during_the_blend_starts_from_the_blend(self):
        self.run_case("blend")

    def test_cancel_lets_go_at_once(self):
        self.run_case("cancel")

    def test_any_moves_at_any_times_stay_inside_the_window(self):
        self.run_case("fuzz")

    def test_the_light_shows_once_holds_and_ends_once(self):
        self.run_case("light")


if __name__ == "__main__":
    unittest.main()
