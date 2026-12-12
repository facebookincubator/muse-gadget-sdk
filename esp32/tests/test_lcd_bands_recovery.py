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

"""boards/muse_lcd_bands.c never hangs a task on a lost piece (seen on the W175 and
Watcher: LVGL spun in wait_for_flushing for a band whose last piece
never came back, and the voice task and the musegadgets worker on its core
starved until the task watchdog fired).

lcd_bands_harness.c compiles the real file against single-threaded fakes
(lcd_bands_fakes/): a wait that would block lets the fake wire finish its
pieces first, a timed one then lets its time pass and fails, and an
unbounded one aborts the harness ("HANG"), since nothing would ever end it.
"""
from pathlib import Path
import re
import os
import subprocess
import tempfile
import unittest

TESTS = Path(__file__).resolve().parent


def fields(line):
    return {k: int(v) for k, v in re.findall(r"(\w+)=(-?\d+)", line)}


class LcdBandsRecoveryTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.exe = Path(cls.tmp.name) / "lcd_bands"
        subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-Werror=vla", "-Wno-unused-function",
                        "-Wno-unused-parameter", "-I", str(TESTS / "lcd_bands_fakes"), "-o", str(cls.exe),
                        str(TESTS / "lcd_bands_harness.c"), "-pthread"], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_video_case(self, case, frames, **env):
        exe = Path(self.tmp.name) / "lcd_bands_video"
        if not exe.exists():
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-Werror=vla", "-Wno-unused-function",
                            "-Wno-unused-parameter", "-DCONFIG_MUSE_VIDEO=1", "-I", str(TESTS / "lcd_bands_fakes"),
                            "-o", str(exe), str(TESTS / "lcd_bands_harness.c"), "-pthread"], check=True)
        e = dict(os.environ, **{k: str(v) for k, v in env.items()})
        r = subprocess.run([str(exe), case, str(frames)], capture_output=True, text=True, timeout=60, env=e)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        head, _, log = r.stdout.partition("--log--\n")
        return fields(head.splitlines()[0]), log

    def test_a_call_s_slow_window_groups_start_where_the_next_scan_can_t_catch_them(self):
        # A call's window groups of ~19 ms, one in seven 1.65x or 1.7x that (a loaded call's slow tail): each starts
        # where the next scan can't catch it written as slowly as the slowest recent one, so none meets a scan once
        # the first slow one has been seen; groups that are never slow are placed as before.
        for pct in (165, 170):
            r, _ = self.run_video_case("slowgroup", 3000, SLOWPCT=pct)
            self.assertLessEqual(r["met"], 1, (pct, r))
        r, _ = self.run_video_case("slowgroup", 3000, SLOWPCT=100)
        self.assertEqual(r["met"], 0, r)

    def test_a_call_video_window_group_that_meets_a_scan_says_where(self):
        # A call's window groups of ~19 ms, one in seven far slower (1.75x): each one that met a scan has its own
        # line, with its rows, its write, the refresh, its start and the row it met at; at 1.3x none meets.
        r, log = self.run_video_case("slowgroup", 200, SLOWPCT=180)
        self.assertGreater(r["met"], 0, r)
        self.assertEqual(r["met_lines"], r["met"], r)
        line = next(l for l in log.splitlines() if "met: a window group" in l)
        self.assertTrue(line.startswith("D "), line)   # debug level: nothing on the send task by default
        for part in ("rows 16-464", "written", "refresh", "behind the scan at its first row", "met at row"):
            self.assertIn(part, line)
        r, _ = self.run_video_case("slowgroup", 1500, SLOWPCT=130)
        self.assertEqual((r["met"], r["met_lines"]), (0, 0), r)

    def run_case(self, case):
        r = subprocess.run([str(self.exe), case], capture_output=True, text=True, timeout=30)
        self.assertNotIn("HANG", r.stdout, r.stdout)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        out, log = r.stdout.split("--log--\n")
        lines = {l.split()[0].split("=")[0]: fields(l) for l in out.splitlines() if l.strip()}
        return lines, log


    def test_a_frame_started_after_a_long_wait_is_checked_against_the_scans_then(self):
        # A call-video frame whose start waited out three refreshes (its task woken late), then written slower than
        # the scan: its write crosses the next scan, and the call counts it as meeting it.
        lines, _ = self.run_case("vstale")
        r = lines["vstale"]
        self.assertEqual((r["waited_refreshes"] >= 2, r["frames"], r["met"]), (True, 1, 1), r)

    def test_a_frame_the_panel_refused_isn_t_counted_in_the_call(self):
        # Three call-video frames, the second's transfer refused: the call's end line counts the two written.
        lines, _ = self.run_case("vfail")
        self.assertEqual(lines["vfail"]["frames"], 2, lines["vfail"])

    def test_a_video_frame_waits_for_a_window_and_rechecks_it(self):
        # Ready 10 ms behind the scan (past its window): it waits for the next scan's, 800 us behind. Then frames
        # ready 10-14 ms behind with every sleep woken 14 ms late (TE going on through the waits): each goes from
        # inside a window or by the old hold, never outside one.
        lines, _ = self.run_case("vstart")
        self.assertGreaterEqual(lines["vwait"]["behind_next"], 800)
        self.assertLess(lines["vwait"]["behind_next"], 3800)
        self.assertGreaterEqual(lines["vlate"]["late_sleeps"], 20, lines["vlate"])   # (the late wakes did run)
        self.assertEqual((lines["vlate"]["bad"], lines["vlate"]["met"]), (0, 0), lines["vlate"])

    def test_a_give_up_after_the_copy_is_claimed_waits_for_it_and_drops_the_piece(self):
        # LVGL's flush wait times out after the sender checked the band's count and claimed its copy (one locked
        # step), before the copy runs: the give-up sees the copy in flight and waits for it; the band is no longer
        # the latest, so its piece isn't sent, and nothing is read from the buffer after.
        lines, _ = self.run_case("claimedcopy")
        r = lines["claimedcopy"]
        self.assertEqual((r["inflight"], r["drawn"], r["reused"], r["copying"]), (1, 0, 0, 0), r)

    def test_a_give_up_hands_the_buffer_back_only_after_a_copy_in_it_ends(self):
        # LVGL gives a band up while a piece's copy is in flight, a slow one (the real memcpy on the sender's
        # thread, preempted in it): its buffer comes back only after that copy's real end (observed in the copy,
        # not from the production flag), the copy holds the band's bytes, and the piece isn't sent.
        lines, _ = self.run_case("slowcopy")
        r = lines["slowcopy"]
        self.assertEqual((r["after_copy"], r["copied"], r["drawn"]), (1, 1, 0), r)

    def test_a_timed_out_band_s_late_done_ends_nothing(self):
        # LVGL's flush wait gives band A up with its last piece still out; A's done comes after, before B is queued
        # (B's flush already armed): it ends nothing, and B ends with its own piece.
        lines, _ = self.run_case("revoke")
        self.assertEqual((lines["revoke1"]["timeout_ready"], lines["revoke1"]["late_ready"]), (0, 0), lines["revoke1"])
        self.assertEqual((lines["revoke2"]["ready"], lines["revoke2"]["busy"]), (1, 0), lines["revoke2"])

    def test_a_band_lvgl_gave_up_never_ends_or_reads_into_the_next(self):
        # A's last piece still on the wire when LVGL, its flush wait timed out, queues B (one piece): A's late done
        # doesn't end B; B ends with its own piece. A given up before it was taken isn't read at all.
        lines, _ = self.run_case("stale")
        self.assertEqual((lines["stale1"]["busy"], lines["stale1"]["flush_ready"], lines["stale1"]["sent"]), (1, 0, 1))
        self.assertEqual((lines["stale2"]["busy"], lines["stale2"]["flush_ready"]), (0, 1))
        self.assertEqual(lines["stale3"]["sent"], 0)
        self.assertEqual((lines["stale4"]["sent"], lines["stale4"]["busy"]), (1, 0))

    def test_bands_flush_and_lvgl_waits_on_a_semaphore(self):
        lines, log = self.run_case("normal")
        self.assertEqual(lines["band"]["wait"], 0)
        self.assertEqual(lines["band"]["flush_ready"], 3)   # one per band, from the last piece's interrupt
        self.assertEqual(lines["band"]["free"], 2)
        self.assertEqual(lines["band"]["async"], 0)
        self.assertEqual(log, "")

    def test_a_lost_piece_gives_the_band_up_and_redraws(self):
        lines, log = self.run_case("lost")
        lost = lines["lost"]
        self.assertEqual(lost["lost_pieces"], 1)
        self.assertEqual(lost["flush_ready"], 1)     # LVGL isn't left flushing
        self.assertEqual(lost["free"], 1)            # the lost piece's buffer stays owed: its done may still come
        self.assertEqual(lost["out"], 0)             # nothing counted in flight
        self.assertEqual(lost["async"], 1)           # the whole screen drawn again
        self.assertEqual(lost["invalidated"], 3)
        self.assertIn("a piece's done never came back", log)
        self.assertEqual(lines["next"]["flush_ready"], 2)   # the next band writes it off and goes out
        self.assertEqual(lines["next"]["lost_pieces"], 1)
        self.assertEqual(lines["next"]["free"], 2)
        self.assertIn("written off", log)

    def test_a_failed_piece_before_the_last_counts_as_a_display_fault(self):
        lines, _ = self.run_case("failed_piece")
        self.assertEqual(lines["failed_piece"]["faults"], 1)   # the frame isn't all on the panel: no prompt arms on it
        self.assertEqual(lines["failed"]["flush_ready"], 1)    # the band still ends once, at its last piece

    def test_a_late_done_is_harmless(self):
        lines, _ = self.run_case("late")
        # The lost piece's done arrives inside piece_lost's settle window: it
        # ends no band and takes nothing off the count it is clearing.
        self.assertEqual(lines["settle"]["delivered"], 1)
        self.assertEqual(lines["settle"]["ended"], 0)
        self.assertEqual(lines["settle"]["out"], 3)  # the 3 in flight piece_lost gives up
        self.assertEqual(lines["late"]["free"], 2)   # never more than two
        self.assertEqual(lines["late"]["flush_ready"], 1)
        self.assertEqual(lines["next"]["flush_ready"], 2)
        self.assertEqual(lines["next"]["lost_flushes"], 0)

    def test_a_stuck_send_task_never_holds_lvgl(self):
        lines, log = self.run_case("stuck")
        self.assertEqual(lines["stuck"]["wait"], 1000)   # FLUSH_WAIT_MS, then LVGL goes on
        self.assertEqual(lines["stuck"]["lost_flushes"], 1)
        second = lines["second"]
        self.assertEqual(second["second"], 0)            # room for one more band
        self.assertEqual(second["third"], -1)            # then the queue is full: the flush fails at once
        self.assertEqual(second["wait3"], 0)
        self.assertEqual(second["faults3"], 1)           # the dropped band is a display fault: no prompt arms on it
        self.assertIn("a band's flush never finished in 1000 ms: the send task is idle", log)

    def test_a_lost_piece_in_a_frame_returns(self):
        lines, log = self.run_case("frame")
        self.assertEqual(lines["frame"]["free"], 1)          # the lost piece's buffer owed
        self.assertEqual(lines["frame"]["flush_ready"], 0)   # no LVGL band was out: none is ended for it
        self.assertEqual(lines["frame2"]["free"], 2)
        self.assertEqual(lines["frame2"]["lost_pieces"], 1)
        self.assertIn("a piece's done never came back", log)


if __name__ == "__main__":
    unittest.main()
