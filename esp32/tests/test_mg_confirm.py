#!/usr/bin/env python3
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

"""Confirming Muse Link setup over the serial console: tools/mg_confirm.py against a
simulated console on a pty, and the firmware's side of the contract on both SDKs."""

from __future__ import annotations

import os
import re
import select
import sys
import tempfile
import threading
import time
import tty
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import mg_confirm  # noqa: E402

ZEPHYR = ROOT.parent / "zephyr"


class Board(threading.Thread):
    """A gadget's console on the far side of a pty: prints `lines`, then answers each
    ">pair.confirm" with the next of `answers` ("confirmed", "consumed" or "none"; None: no answer; any lines after
    the answer's own go out in the same write; a (lines, answer) pair prints those lines just before the answer)."""

    def __init__(self, master: int, lines: list[str], answers: list[str]):
        super().__init__(daemon=True)
        self.master, self.answers, self.commands = master, list(answers), []
        self.stop = False
        os.write(master, "".join(f"{ln}\n" for ln in lines).encode())

    def run(self) -> None:
        buf = b""
        while not self.stop:
            if not select.select([self.master], [], [], 0.05)[0]:
                continue
            try:
                buf += os.read(self.master, 256)
            except OSError:
                return
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                self.commands.append(line)
                if line == b">pair.confirm":
                    answer = self.answers.pop(0) if self.answers else "none"
                    before = ""
                    if isinstance(answer, tuple):
                        before, answer = answer[0] + "\n", answer[1]
                    if answer is not None:
                        os.write(self.master, f"I (1) noise\n{before}@pair.confirm {answer}\n".encode())


class SlowBoard(threading.Thread):
    """A gadget whose console is slow: setup 1 waits ("@pair.pending"); the first ">pair.confirm" confirms it, but
    its "@pair.confirm confirmed" reaches the tool 2.5 s later. Setup 2 starts waiting 1 s after that press, and its
    marker, printed after that answer, reaches the tool with it (the console keeps the gadget's order). Each later
    press confirms the setup waiting then, or answers "none"."""

    DELAY_S = 2.5

    def __init__(self, master: int):
        super().__init__(daemon=True)
        self.master, self.commands, self.confirmed, self.stop = master, [], 0, False
        self.out: list[tuple[float, bytes]] = [(0.0, b"@pair.pending\n")]
        self.waiting = 1           # setup 1 waits
        self.second_at = None      # when setup 2 starts waiting

    def _say(self, at: float, data: bytes) -> None:
        self.out.append((max(at, self.out[-1][0] if self.out else 0.0), data))   # in order, never ahead of earlier lines

    def run(self) -> None:
        buf = b""
        while not self.stop:
            now = time.monotonic()
            if self.second_at is not None and now >= self.second_at:
                self.second_at, self.waiting = None, self.waiting + 1
                self._say(now, b"@pair.pending\n")
            while self.out and self.out[0][0] <= now:
                os.write(self.master, self.out.pop(0)[1])
            if not select.select([self.master], [], [], 0.02)[0]:
                continue
            try:
                buf += os.read(self.master, 256)
            except OSError:
                return
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                self.commands.append(line)
                if line != b">pair.confirm":
                    continue
                now = time.monotonic()
                if not self.waiting:
                    self._say(now, b"@pair.confirm none\n")
                    continue
                self.waiting -= 1
                self.confirmed += 1
                if self.confirmed == 1:
                    self._say(now + self.DELAY_S, b"I (1) noise\n@pair.confirm confirmed\n")
                    self.second_at = now + 1.0
                else:
                    self._say(now, b"@pair.confirm confirmed\n")


class MgConfirmTest(unittest.TestCase):
    def setUp(self) -> None:
        self.master, slave = os.openpty()
        tty.setraw(slave)   # a board's console doesn't echo
        self.port = os.ttyname(slave)
        self.addCleanup(os.close, slave)   # keeps the pty open while the tool reopens it
        self.addCleanup(os.close, self.master)

    def board(self, lines, answers) -> Board:
        b = Board(self.master, lines, answers)
        b.start()

        def stop():
            b.stop = True
            b.join(2)

        self.addCleanup(stop)   # before the pty closes
        return b

    def test_watch_answers_the_pending_confirmation(self) -> None:
        b = self.board(["I (10) link.app: setup stage: advertising -> confirm", "@pair.pending"], ["confirmed"])
        out = []
        self.assertEqual(mg_confirm.watch(self.port, 1, 5.0, out=out.append), 0)
        self.assertEqual(b.commands, [b">pair.confirm"])
        self.assertEqual(out, ["confirmed setup (1)"])

    def test_watch_sends_nothing_without_a_pending_confirmation(self) -> None:
        b = self.board(["I (10) boot", "bench: keys d (talk down)"], [])
        self.assertEqual(mg_confirm.watch(self.port, 1, 0.6, out=lambda _: None), 1)
        self.assertEqual(b.commands, [])

    def test_a_press_taken_but_not_confirming_is_never_reported_as_confirmed(self) -> None:
        # The prompt not on show yet: the press is the prompt's but confirms nothing, and is tried again.
        b = self.board(["@pair.pending"], ["consumed", "confirmed"])
        out = []
        self.assertEqual(mg_confirm.watch(self.port, 1, 5.0, out=out.append), 0)
        self.assertEqual(b.commands, [b">pair.confirm", b">pair.confirm"])
        self.assertEqual(out, ["confirmed setup (1)"])

    def test_a_prompt_is_pressed_again_until_its_deadline(self) -> None:
        # A prompt that keeps taking the press without confirming (shown late, a dark screen woken first) waits
        # for the phone's 60 s, so the tool presses again till then, not for a few seconds. The clock is
        # simulated: each wait passes in a twentieth of its time.
        b = self.board(["@pair.pending"], ["consumed"] * 20 + ["confirmed"])
        clock = [time.monotonic()]
        real_sleep = time.sleep

        def sleep(secs: float) -> None:
            real_sleep(secs / 20)
            clock[0] += secs

        out = []
        with mock.patch.object(mg_confirm.time, "monotonic", lambda: clock[0]), \
                mock.patch.object(mg_confirm.time, "sleep", sleep):
            start = clock[0]
            self.assertEqual(mg_confirm.watch(self.port, 1, 120.0, out=out.append), 0)
        self.assertEqual(out, ["confirmed setup (1)"])
        self.assertEqual(len(b.commands), 21)
        self.assertGreater(clock[0] - start, 6.0)   # well past the few seconds it used to stop at

    def test_a_waiting_prompt_never_keeps_the_tool_past_its_secs(self) -> None:
        # The prompt's deadline is the phone's 60 s, but the caller's --secs is the tool's own end: with a prompt that
        # keeps taking the press without confirming, watch gives up at --secs, not 60 s after the first answer.
        # Simulated clock, as above.
        self.board(["@pair.pending"], ["consumed"] * 400)
        clock = [time.monotonic()]
        real_sleep = time.sleep

        def sleep(secs: float) -> None:
            real_sleep(secs / 20)
            clock[0] += secs

        out = []
        with mock.patch.object(mg_confirm.time, "monotonic", lambda: clock[0]), \
                mock.patch.object(mg_confirm.time, "sleep", sleep):
            start = clock[0]
            self.assertEqual(mg_confirm.watch(self.port, 1, 10.0, out=out.append), 1)
        self.assertLessEqual(clock[0] - start, 10.0)
        self.assertEqual(out, ["setup was waiting, but the confirmation didn't take: the press confirmed nothing"])

    def test_a_late_answer_never_moves_the_prompts_deadline(self) -> None:
        # The prompt's deadline is fixed when it arrives (the phone's 60 s from its @pair.pending): a press first
        # taken late in it ("consumed" after 50 s with no answer) doesn't buy another 60 s. Simulated clock, as above.
        b = self.board(["@pair.pending"], [None] * 15 + ["consumed"] * 400)
        clock = [time.monotonic()]
        real_sleep = time.sleep

        def sleep(secs: float) -> None:
            real_sleep(secs / 20)
            clock[0] += secs

        out = []
        with mock.patch.object(mg_confirm.time, "monotonic", lambda: clock[0]), \
                mock.patch.object(mg_confirm.time, "sleep", sleep):
            start = clock[0]
            self.assertEqual(mg_confirm.watch(self.port, 1, 120.0, out=lambda m: out.append((m, clock[0] - start))), 1)
        self.assertEqual(len(out), 1)
        self.assertTrue(out[0][0].startswith("setup was waiting, but the confirmation didn't take"), out)
        self.assertGreater(len(b.commands), 16)   # presses past the silent ones, taken but confirming nothing
        self.assertLessEqual(out[0][1], mg_confirm.CONFIRM_TIMEOUT_S + 1.0)   # gave up at the prompt's 60 s

    def test_a_slow_answer_is_waited_for_before_the_press_goes_again(self) -> None:
        # A slow console: the first press's "confirmed" arrives 2.5 s after it, past the 2 s an answer gets, and a
        # second setup comes up in that time. The tool reads on, sending nothing, till the late answer arrives, so the
        # first press is counted once and only the second setup's own marker gets the next press: --count 2 confirms
        # and counts both, --count 1 exits after the first with the second setup untouched.
        for count, presses, out_want in ((2, 2, ["confirmed setup (1)", "confirmed setup (2)"]),
                                         (1, 1, ["confirmed setup (1)"])):
            with self.subTest(count=count):
                master, slave = os.openpty()
                tty.setraw(slave)
                try:
                    b = SlowBoard(master)
                    b.start()
                    out = []
                    try:
                        self.assertEqual(mg_confirm.watch(os.ttyname(slave), count, 8.0, out=out.append), 0)
                        time.sleep(0.3)   # anything the board still had to take
                    finally:
                        b.stop = True
                        b.join(2)
                    self.assertEqual(out, out_want)
                    self.assertEqual(b.commands, [b">pair.confirm"] * presses)
                    self.assertEqual(b.confirmed, presses)   # each confirmed setup counted, none confirmed uncounted
                finally:
                    os.close(slave)
                    os.close(master)

    def test_a_new_prompt_read_with_an_answer_is_answered_too(self) -> None:
        # The confirmation's answer and the next prompt's @pair.pending in one read: that prompt is answered as well.
        b = self.board(["@pair.pending"], ["confirmed\n@pair.pending", "confirmed"])
        out = []
        self.assertEqual(mg_confirm.watch(self.port, 2, 5.0, out=out.append), 0)
        self.assertEqual(b.commands, [b">pair.confirm", b">pair.confirm"])
        self.assertEqual(out, ["confirmed setup (1)", "confirmed setup (2)"])

    def test_a_takeovers_prompt_is_confirmed_once(self) -> None:
        # A takeover (a second hello over the prompt): the press is taken but confirms nothing ("consumed") while its
        # hello is answered, then the prompt is put up again, announced anew, and the next press confirms it. That
        # marker, printed before the "confirmed", is the confirmation's own: it's never pressed for again.
        b = self.board(["@pair.pending"], ["consumed", ("@pair.pending", "confirmed")])
        out = []
        self.assertEqual(mg_confirm.watch(self.port, 0, 2.0, out=out.append), 0)
        self.assertEqual(b.commands, [b">pair.confirm", b">pair.confirm"])
        self.assertEqual(out, ["confirmed setup (1)"])

    def test_a_takeovers_marker_read_with_the_first_is_confirmed_once(self) -> None:
        # A takeover before the tool reads anything: the prompt's @pair.pending and the takeover's (it put the prompt
        # up again) come in one read. Both were printed before the "confirmed" that answers them, so that confirmation
        # is theirs: the prompt is pressed for and counted once, never pressed for again as a second prompt.
        b = self.board(["@pair.pending", "@pair.pending"], ["confirmed"])
        out = []
        self.assertEqual(mg_confirm.watch(self.port, 0, 1.5, out=out.append), 0)
        self.assertEqual(b.commands, [b">pair.confirm"])
        self.assertEqual(out, ["confirmed setup (1)"])

    def test_a_prompt_read_during_another_keeps_its_own_deadline(self) -> None:
        # A new prompt's marker read while the tool still presses for an earlier one comes back to it once that one
        # is over: its 60 s count from when it arrived, not from when it's read again, so the tool never presses past
        # the phone's give-up time for it. Simulated clock, as above.
        self.board(["@pair.pending"], ["consumed\n@pair.pending"] + [None] * 400)
        clock = [time.monotonic()]
        real_sleep = time.sleep

        def sleep(secs: float) -> None:
            real_sleep(secs / 20)
            clock[0] += secs

        out = []
        with mock.patch.object(mg_confirm.time, "monotonic", lambda: clock[0]), \
                mock.patch.object(mg_confirm.time, "sleep", sleep):
            start = clock[0]
            self.assertEqual(mg_confirm.watch(self.port, 1, 70.0, out=lambda m: out.append((m, clock[0] - start))), 1)
        self.assertEqual(len(out), 2, out)
        self.assertTrue(all(m.startswith("setup was waiting") for m, _ in out), out)
        self.assertLessEqual(out[1][1], mg_confirm.CONFIRM_TIMEOUT_S + 2.0)   # the second prompt's 60 s too

    def test_now_never_keeps_the_tool_past_its_secs(self) -> None:
        # --now with --secs: a prompt that keeps taking the press without confirming ends the tool at --secs, not at
        # the prompt's 60 s deadline. Simulated clock, as above.
        self.board([], ["consumed"] * 400)
        clock = [time.monotonic()]
        real_sleep = time.sleep

        def sleep(secs: float) -> None:
            real_sleep(secs / 20)
            clock[0] += secs

        with mock.patch.object(mg_confirm.time, "monotonic", lambda: clock[0]), \
                mock.patch.object(mg_confirm.time, "sleep", sleep), mock.patch("builtins.print") as said:
            start = clock[0]
            self.assertEqual(mg_confirm.main([self.port, "--now", "--secs", "10"]), 1)
        self.assertLessEqual(clock[0] - start, 10.0)
        said.assert_called_with("nothing to confirm")

    def test_a_wait_never_goes_negative_as_its_end_passes(self) -> None:
        # The end can pass between a loop's check and the wait it computes from it (here every clock read takes
        # 40 ms): the wait is then 0, never negative (time.sleep() raises on one), for any --secs, waiting for a
        # prompt or pressing for one that never answers. Simulated clock, as above.
        clock = [time.monotonic()]
        real_sleep = time.sleep

        def monotonic() -> float:
            clock[0] += 0.04
            return clock[0]

        def sleep(secs: float) -> None:
            real_sleep(secs / 20)   # raises on a negative wait, as the real one
            clock[0] += secs

        with mock.patch.object(mg_confirm.time, "monotonic", monotonic), \
                mock.patch.object(mg_confirm.time, "sleep", sleep):
            for i in range(14):   # --secs over one whole loop's period, 10 ms apart
                self.assertEqual(mg_confirm.watch(self.port, 1, 0.5 + i * 0.01, out=lambda _: None), 1)
            self.board(["@pair.pending"], [None] * 400)
            out = []
            self.assertEqual(mg_confirm.watch(self.port, 1, 7.0, out=out.append), 1)
        self.assertEqual(out, ["setup was waiting, but the confirmation didn't take: no answer"])

    def test_confirm_now_fails_when_the_press_only_was_taken(self) -> None:
        self.board([], ["consumed", "consumed", "consumed"])
        self.assertFalse(mg_confirm.confirm_now(self.port, tries=1.5))

    def test_watch_reports_a_confirmation_that_did_not_take(self) -> None:
        self.board(["@pair.pending"], ["none"])
        out = []
        self.assertEqual(mg_confirm.watch(self.port, 1, 1.0, out=out.append), 1)
        self.assertIn("nothing pending", out[0])

    def test_a_shipping_build_refuses(self) -> None:
        # Gadget setup v2: only bench builds take the console's press.
        self.board(["@pair.pending"], ["disabled", "disabled"])
        out = []
        self.assertEqual(mg_confirm.watch(self.port, 1, 3.0, out=out.append), 2)
        self.assertIn("MUSE_BENCH=1", out[0])
        with self.assertRaises(mg_confirm.ConfirmDisabled):
            mg_confirm.confirm_now(self.port, tries=2.0)

    def test_console_secrets_never_reach_the_log_or_the_screen(self) -> None:
        # A console line from older firmware carrying an SDK token (or any record
        # with one): the saved log and the echo mask it (tools/redact.py), and the
        # log is private.
        fake = "mgst_FAKEfakeFAKEfake0123456789abcdefghijklmnopq"
        self.board([f"I (12) link.pairing: pairing_confirmed carries SDK token {fake}",
                    '{"type":"status","status":"pairing_confirmed","sdk_token":"' + fake + '"}',
                    "@pair.pending"], ["confirmed"])
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        path = Path(tmp.name) / "console.log"
        echoed = []
        console = mg_confirm.Console(self.port, str(path), echo=echoed.append)
        try:
            end = time.monotonic() + 3.0
            while time.monotonic() < end and not any(b"@pair.pending" in ln for ln in echoed):
                console.read_lines()
        finally:
            console.close()
        text = path.read_bytes() + b"".join(echoed)
        self.assertIn(b"@pair.pending", text)
        self.assertIn(b"<redacted: 48 chars, sha256 ", text)
        for i in range(5, len(fake) - 6):
            self.assertNotIn(fake[i:i + 6].encode(), text)
        self.assertEqual(path.stat().st_mode & 0o777, 0o600)

    def test_an_existing_log_is_made_private(self) -> None:
        # O_CREAT's 0600 applies only to a new file; a log left world-readable is tightened too.
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        path = Path(tmp.name) / "console.log"
        path.write_bytes(b"old\n")
        path.chmod(0o644)
        mg_confirm.Console(self.port, str(path)).close()
        self.assertEqual(path.stat().st_mode & 0o777, 0o600)
        self.assertEqual(path.read_bytes(), b"old\n")


class FirmwareContractTest(unittest.TestCase):
    """Both SDKs print the same marker and take the same line, and the command is the
    talk button's setup path, never push-to-talk."""

    def test_esp32_console(self) -> None:
        src = (ROOT / "components" / "muse" / "muse_input.c").read_text()
        body = re.search(r'if \(!strcmp\(line, "pair\.confirm"\)\) \{(.*?)\n    \}', src, re.S)
        self.assertIsNotNone(body, "muse_input.c takes >pair.confirm")
        self.assertIn("muse_link_bench_confirm(&confirmed)", body.group(1))
        self.assertIn('"@pair.confirm %s\\n", confirmed ? "confirmed" : taken ? "consumed" : "none"', body.group(1))
        self.assertIn('printf("@pair.pending\\n")', src)
        # A simulated press only in bench builds (the Muse Gadget setup
        # contract, the button): the option is off by default and on only in
        # the bench overlay.
        gated = body.group(1).split("#else")
        self.assertEqual(len(gated), 2, "the press sits behind CONFIG_MUSE_PAIR_CONFIRM_CONSOLE")
        self.assertIn("#if CONFIG_MUSE_PAIR_CONFIRM_CONSOLE", body.group(1).split("muse_link_bench_confirm(&confirmed)")[0])
        self.assertNotIn("muse_link_bench_confirm(&confirmed)", gated[1])
        self.assertIn('"@pair.confirm disabled\\n"', gated[1])
        kconfig = (ROOT / "components" / "muse" / "Kconfig").read_text()
        option = re.search(r"config MUSE_PAIR_CONFIRM_CONSOLE\n(.*?)\n\n", kconfig, re.S)
        self.assertIsNotNone(option)
        self.assertIn("default n", option.group(1))
        overlays = sorted(p.name for p in (ROOT / "devices").glob("sdkconfig.*")
                          if "CONFIG_MUSE_PAIR_CONFIRM_CONSOLE=y" in p.read_text())
        self.assertEqual(overlays, ["sdkconfig.muse-bench"])
        for defaults in ROOT.glob("sdkconfig.defaults*"):
            self.assertNotIn("CONFIG_MUSE_PAIR_CONFIRM_CONSOLE=y", defaults.read_text())

    def test_zephyr_bench(self) -> None:
        # The automation tools: one switch, CONFIG_MG_AUTOMATION, off by
        # default (release builds) and on in overlay-bench.conf (lab and CI).
        # The bench console (CONFIG_MG_BENCH) is in every build; its
        # >pair.confirm presses only with automation, else answers disabled
        # (a shipping build is confirmed with the button alone, as the ESP32).
        kconfig = (ZEPHYR / "Kconfig.mg").read_text()
        auto = re.search(r"config MG_AUTOMATION\n(.*?)\n\n", kconfig, re.S)
        self.assertIsNotNone(auto)
        self.assertNotIn("default y", auto.group(1))
        self.assertIn("CONFIG_MG_AUTOMATION=y", (ZEPHYR / "overlay-bench.conf").read_text())
        bench = (ZEPHYR / "src" / "mg_bench.c").read_text()
        self.assertIn('strcmp(line, "pair.confirm")', bench)
        # Automation, or bench mode (CONFIG_MG_BENCH_MODE: a never-shipped image).
        press = re.search(r"#if defined\(CONFIG_MG_AUTOMATION\)(?: \|\| defined\(CONFIG_MG_BENCH_MODE\))?\n"
                          r"(.*?)#else\n(.*?)#endif", bench, re.S)
        self.assertIsNotNone(press, "the press sits behind CONFIG_MG_AUTOMATION")
        self.assertIn("mg_setup_confirm_pending() && mg_setup_button(false)", press.group(1))   # injected: never real
        self.assertIn('"@pair.confirm %s\\n", confirmed ? "confirmed" : "none"', press.group(1))
        self.assertNotIn("mg_setup_button(", press.group(2))
        self.assertIn('"@pair.confirm disabled\\n"', press.group(2))
        setup = (ZEPHYR / "src" / "mg_setup.c").read_text()
        self.assertRegex(setup, r'#if defined\(CONFIG_MG_AUTOMATION\)[^#]*printk\("@pair\.pending\\n"\);')


if __name__ == "__main__":
    unittest.main()
