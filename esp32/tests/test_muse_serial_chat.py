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

"""Typed turns over the serial console: the board's side (muse_chat_text.c) against
the host's (tools/muse/chat.py), and how tools/muse/avatar.py reads Muse's reply."""

from __future__ import annotations

import io
import json
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_child import run_child  # noqa: E402 (macOS's pipe deadlock on a driver's input: host_child.py)


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools" / "muse"))

import avatar  # noqa: E402
import chat  # noqa: E402

CONSOLE_LINE = 400   # muse_chat_text.c
SERIAL_LINE = 1024   # muse_input.c: the longest line the board takes

TRICKY = (
    'Plain words, "quotes", back\\slashes \\n that aren\'t newlines,\n'
    "real newlines\r\n\ttabs, a bell \x07, DEL \x7f, café, 日本語, "
    "emoji \U0001F989\U0001F9E1, and a ``` fence.\n"
)


class HarnessTest(unittest.TestCase):
    binary: Path

    @classmethod
    def setUpClass(cls) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            raise unittest.SkipTest("C compiler not available")
        cls.tmp = tempfile.TemporaryDirectory()
        cls.binary = Path(cls.tmp.name) / "muse_serial_chat_harness"
        proc = subprocess.run(
            [
                *cc,
                "-include",
                str(ROOT / "tests" / "host_compat.h"),
                "-std=gnu11",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-I",
                str(ROOT / "components" / "muse"),
                str(ROOT / "tests" / "muse_serial_chat_harness.c"),
                str(ROOT / "components" / "muse" / "muse_chat_text.c"),
                str(ROOT / "components" / "muse" / "muse_text.c"),
                "-o",
                str(cls.binary),
            ],
            cwd=ROOT,
            text=True,
            capture_output=True,
        )
        if proc.returncode:
            raise AssertionError(proc.stdout + proc.stderr)

    @classmethod
    def tearDownClass(cls) -> None:
        cls.tmp.cleanup()

    def run_harness(self, mode: str, data: bytes) -> bytes:
        proc = run_child([str(self.binary), mode], input=data, capture_output=True)
        self.assertEqual(proc.returncode, 0, msg=proc.stderr.decode())
        return proc.stdout

    def frames(self, text: str) -> list[dict]:
        out = self.run_harness("console", text.encode())
        self.assertTrue(out.endswith(b"\n"))
        frames = []
        for line in out.split(b"\n")[:-1]:
            self.assertLessEqual(len(line) + 1, CONSOLE_LINE, msg=line)
            self.assertTrue(line.startswith(b"@chat {"), msg=line)
            frames.append(json.loads(line[len("@chat "):]))
        return frames

    def test_reply_survives_the_console(self) -> None:
        for text in (TRICKY, TRICKY * 40, "x" * 239, "x" * 240, "\U0001F989" * 300, ""):
            with self.subTest(length=len(text)):
                frames = self.frames(text)
                self.assertEqual([f["seq"] for f in frames], list(range(frames[0]["seq"], frames[0]["seq"] + len(frames))))
                reply = chat.Reply()
                for f in frames:
                    reply.feed(f)
                self.assertEqual(reply.message(0), text)
                self.assertEqual(reply.message(1), "")
                self.assertTrue(reply.intact())
                self.assertEqual(frames[0], {"seq": frames[0]["seq"], "type": "sent", "bytes": 12})
                self.assertEqual(frames[1]["on"], True)
                self.assertEqual(frames[-2]["messages"], 2)
                self.assertEqual(frames[-1], {"seq": frames[-1]["seq"], "type": "error", "text": "TOO LONG"})

    def test_long_text_splits_between_characters(self) -> None:
        frames = [f for f in self.frames("é\U0001F989" * 500) if f["type"] == "text" and f["msg"] == 0]
        self.assertGreater(len(frames), 1)
        for f in frames:
            self.assertTrue(f["text"])
            self.assertNotIn("�", f["text"])

    def test_message_survives_the_trip_in(self) -> None:
        for text in (TRICKY, TRICKY * 40, "\\" * 1000, "\n" * 1000, "", "a\\"):
            with self.subTest(length=len(text)):
                lines = chat.split_message(text)
                data = text.replace("\0", "").encode()
                self.assertEqual(lines[-1][1], len(data))
                payloads = []
                for i, (line, total) in enumerate(lines):
                    self.assertLessEqual(len(line), SERIAL_LINE - 1)
                    prefix = b">chat=" if i == len(lines) - 1 else b">chat+="
                    self.assertTrue(line.startswith(prefix) and line.endswith(b"\n"), msg=line[:40])
                    payloads.append(line[len(prefix):])
                out = self.run_harness("unescape", b"".join(payloads))
                got, sizes = b"", []
                while out:
                    n, _, rest = out.partition(b":")
                    got += rest[: int(n)]
                    sizes.append(len(got))
                    out = rest[int(n):]
                self.assertEqual(got, data)
                self.assertEqual(sizes, [total for _, total in lines])


class ReplyTest(unittest.TestCase):
    def test_final_replaces_short_stream(self) -> None:
        r = chat.Reply()
        r.feed({"type": "text", "msg": 0, "text": "Hel"})
        r.feed({"type": "final", "msg": 0, "text": "Hello"})
        r.feed({"type": "message_done", "msg": 0, "bytes": 5})
        r.feed({"type": "text", "msg": 1, "text": "Bye"})
        r.feed({"type": "message_done", "msg": 1, "bytes": 3})
        self.assertEqual(r.messages, ["Hello", "Bye"])
        self.assertEqual(r.text, "Hello\n\nBye")
        self.assertTrue(r.intact())

    def test_a_final_after_message_done_replaces_the_message(self) -> None:
        # The board's word for a message emptied (or given other text) after its message_done.
        r = chat.Reply()
        r.feed({"type": "text", "msg": 0, "text": "Dr"})
        r.feed({"type": "final", "msg": 0, "text": "Draft"})
        r.feed({"type": "message_done", "msg": 0, "bytes": 5})
        r.feed({"type": "final", "msg": 0, "text": ""})
        r.feed({"type": "message_done", "msg": 0, "bytes": 0})
        self.assertEqual(r.messages, [""])
        self.assertTrue(r.intact())

    def test_short_message_isnt_intact(self) -> None:
        r = chat.Reply()
        r.feed({"type": "text", "msg": 0, "text": "Hel"})
        r.feed({"type": "message_done", "msg": 0, "bytes": 5})
        self.assertFalse(r.intact())


class PrinterTest(unittest.TestCase):
    """What a typed turn shows on screen while its reply streams in."""

    def shows(self, frames) -> str:
        out = io.StringIO()
        p = chat.Printer(out)
        for f in frames:
            p.feed(f)
        return out.getvalue()

    def test_one_message_streams_as_it_comes(self) -> None:
        self.assertEqual(self.shows([
            {"type": "text", "msg": 0, "text": "Hi "},
            {"type": "text", "msg": 0, "text": "there"},
            {"type": "message_done", "msg": 0, "bytes": 8},
            {"type": "done", "messages": 1, "complete": True},
        ]), "Hi there\n")

    def test_messages_streaming_together_dont_interleave(self) -> None:
        self.assertEqual(self.shows([
            {"type": "text", "msg": 0, "text": "all this time, and to"},
            {"type": "text", "msg": 1, "text": "Hi Hassan, "},
            {"type": "text", "msg": 0, "text": " finally catch up"},
            {"type": "text", "msg": 1, "text": "good to hear from you!"},
            {"type": "message_done", "msg": 1, "bytes": 33},
            {"type": "text", "msg": 0, "text": " the way you hoped."},
            {"type": "message_done", "msg": 0, "bytes": 57},
            {"type": "done", "messages": 2, "complete": True},
        ]), "all this time, and to finally catch up the way you hoped.\n"
            "Hi Hassan, good to hear from you!\n")

    def test_held_message_streams_once_its_turn_comes(self) -> None:
        self.assertEqual(self.shows([
            {"type": "text", "msg": 0, "text": "One"},
            {"type": "text", "msg": 1, "text": "Tw"},
            {"type": "message_done", "msg": 0, "bytes": 3},
            {"type": "text", "msg": 1, "text": "o"},
            {"type": "message_done", "msg": 1, "bytes": 3},
            {"type": "done", "messages": 2, "complete": True},
        ]), "One\nTwo\n")

    def test_final_shows_only_what_the_stream_missed(self) -> None:
        self.assertEqual(self.shows([
            {"type": "text", "msg": 0, "text": "Hel"},
            {"type": "final", "msg": 0, "text": "Hello"},
            {"type": "message_done", "msg": 0, "bytes": 5},
            {"type": "done", "messages": 1, "complete": True},
        ]), "Hello\n")

    def test_long_final_comes_in_several_lines(self) -> None:
        whole = "x" * 300 + "y" * 300
        finals = [{"type": "final", "msg": 1, "text": whole[i:i + 240]} for i in range(0, len(whole), 240)]
        self.assertEqual(self.shows([
            {"type": "text", "msg": 0, "text": "One"},
            {"type": "text", "msg": 1, "text": "x" * 10},
            *finals,
            {"type": "message_done", "msg": 1, "bytes": len(whole)},
            {"type": "message_done", "msg": 0, "bytes": 3},
            {"type": "text", "msg": 2, "text": "x" * 10},
            *[dict(f, msg=2) for f in finals],
            {"type": "message_done", "msg": 2, "bytes": len(whole)},
            {"type": "done", "messages": 3, "complete": True},
        ]), "One\n" + whole + "\n" + whole + "\n")

    def test_failed_turn_still_shows_held_messages(self) -> None:
        out = io.StringIO()
        p = chat.Printer(out)
        for f in ({"type": "text", "msg": 0, "text": "First"},
                  {"type": "text", "msg": 1, "text": "Second"},
                  {"type": "error", "text": "CAN'T REACH MUSE"}):
            p.feed(f)
        self.assertEqual(out.getvalue(), "First")
        p.finish()
        p.finish()
        self.assertEqual(out.getvalue(), "First\nSecond\n")

    def test_cut_off_reply_still_shows_held_messages(self) -> None:
        self.assertEqual(self.shows([
            {"type": "text", "msg": 0, "text": "First"},
            {"type": "text", "msg": 1, "text": "Second"},
            {"type": "done", "messages": 2, "complete": False},
        ]), "First\nSecond\n")


class ExtractTest(unittest.TestCase):
    code = (ROOT / "avatar" / "muse_pixel.c").read_text()

    def test_finds_the_file(self) -> None:
        for reply in (
            f"Here I am:\n\n```c\n{self.code}```\n",
            f"```c\n{self.code}",
            self.code,
            f"```\nint x;\n```\n\n```c\n{self.code}```\nThat's me.",
        ):
            self.assertEqual(avatar.extract_c(reply), self.code.strip() + "\n")

    def test_no_file(self) -> None:
        self.assertIsNone(avatar.extract_c("NO AVATAR: looked in my profile"))
        self.assertIsNone(avatar.extract_c("```c\nint main(void) { return 0; }\n```\n"))

    def test_description(self) -> None:
        copyright = self.code.split("\n", 1)[0]
        apache = "/*\n * Copyright (c) Meta Platforms, Inc. and affiliates.\n *\n * Licensed under the Apache License.\n */"
        for header in (copyright, apache):
            for body in ("/*\n * Pip: a round teal owl\n * with amber eyes.\n */\n", "// Pip: a round teal owl\n// with amber eyes.\n"):
                self.assertEqual(avatar.description(f"{header}\n\n{body}#include <math.h>\n"),
                                 "Pip: a round teal owl with amber eyes.")
            self.assertIsNone(avatar.description(f"{header}\n\n#include <math.h>\n"))


class PacingTest(unittest.TestCase):
    """The Watcher's CH342 drops bytes from whole packets: chat goes to it paced."""

    WATCHER = [SimpleNamespace(device=f"/dev/cu.usbmodem56D5057217{n}", vid=0x1A86, pid=0x55D2,
                               serial_number="56D5057217") for n in (1, 3)]
    STICKS3 = SimpleNamespace(device="/dev/cu.usbmodem1101", vid=0x303A, pid=0x1001, serial_number="AA:BB")

    class Ser:
        baudrate = 115200

        def __init__(self):
            self.writes = []

        def write(self, data):
            self.writes.append(bytes(data))
            return len(data)

        def flush(self):
            pass

    def board(self, paced):
        b = chat.Board.__new__(chat.Board)
        b.ser, b.paced = self.Ser(), paced
        return b

    def test_watcher_takes_commands_on_its_s3_port(self) -> None:
        found = chat.ports.command_ports(self.WATCHER + [self.STICKS3])
        self.assertEqual(found, [self.STICKS3.device, self.WATCHER[1].device])
        self.assertTrue(chat.ports.paced(self.WATCHER[1].device, self.WATCHER))
        self.assertFalse(chat.ports.paced(self.STICKS3.device, [self.STICKS3]))

    def test_core2_takes_either_usb_bridge(self) -> None:
        cp2104 = SimpleNamespace(device="/dev/cu.usbserial-01", vid=0x10C4, pid=0xEA60,
                                 serial_number="0242")
        ch9102 = SimpleNamespace(device="/dev/cu.wchusbserial-01", vid=0x1A86, pid=0x55D4,
                                 serial_number="5413")
        self.assertEqual(chat.ports.find("core2", ports=[cp2104]), cp2104.device)
        self.assertEqual(chat.ports.find("core2", ports=[ch9102]), ch9102.device)
        self.assertEqual(chat.ports.command_ports([cp2104, self.STICKS3]),
                         [self.STICKS3.device, cp2104.device])
        with self.assertRaises(chat.ports.NotFound):
            chat.ports.find("core2", ports=[])
        with self.assertRaises(chat.ports.NotFound):
            chat.ports.find("core2", ports=[cp2104, ch9102])

    def test_atoms3_finds_stock_or_idf_usb_without_listing_ports_twice(self) -> None:
        stock = SimpleNamespace(device="/dev/cu.usbmodem2101", vid=0x303A, pid=0x8120,
                                serial_number="A1")
        self.assertEqual(chat.ports.find("atoms3", ports=[self.STICKS3]), self.STICKS3.device)
        self.assertEqual(chat.ports.find("atoms3", ports=[stock]), stock.device)
        self.assertEqual(chat.ports.command_ports([self.STICKS3]), [self.STICKS3.device])
        self.assertEqual(chat.ports.command_ports([self.STICKS3, stock]),
                         [self.STICKS3.device, stock.device])
        ch9102 = SimpleNamespace(device="/dev/cu.wchusbserial-01", vid=0x1A86, pid=0x55D4,
                                 serial_number="5413")
        self.assertEqual(chat.ports.command_ports([ch9102]), [ch9102.device])

    def test_lcd7_uses_ch343_for_chat_and_flash(self) -> None:
        lcd7 = SimpleNamespace(device="/dev/cu.usbmodem12345", vid=0x1A86, pid=0x55D3,
                               serial_number="12345")
        self.assertEqual(chat.ports.find("lcd7", ports=[lcd7]), lcd7.device)
        self.assertIn(lcd7.device, chat.ports.command_ports([lcd7]))
        self.assertFalse(chat.ports.paced(lcd7.device, [lcd7]))

    def test_p4lcd35_uses_ch343_for_chat_and_flash(self) -> None:
        board = SimpleNamespace(device="/dev/cu.wchusbserial5", vid=0x1A86, pid=0x55D3,
                                serial_number="5")
        self.assertEqual(chat.ports.find("p4lcd35", ports=[board]), board.device)
        self.assertIn(board.device, chat.ports.command_ports([board]))
        self.assertFalse(chat.ports.paced(board.device, [board]))

    def test_paced_writes_are_small_and_whole(self) -> None:
        line = chat.split_message("x" * 2000)[0][0]
        b = self.board(True)
        b.write(line)
        self.assertEqual(b"".join(b.ser.writes), line)
        self.assertLessEqual(max(map(len, b.ser.writes)), 64)

    def test_unpaced_writes_go_at_once(self) -> None:
        b = self.board(False)
        b.write_line("status")
        b.wake()
        self.assertEqual(b.ser.writes, [b">status\n"])



class ConsoleLineTest(unittest.TestCase):
    def test_a_line_break_cant_start_another_command(self) -> None:
        # app.py builds commands from file names: "x.png\n>sdk_token=..." mustn't reach the console.
        board = chat.Board.__new__(chat.Board)
        sent = []
        board.write = sent.append
        board.write_line("files.upload=cat.png")
        self.assertEqual(sent, [b">files.upload=cat.png\n"])
        for bad in ("files.upload=x.png\n>sdk_token=mgst_x", "app.put=a\rb"):
            with self.assertRaises(ValueError):
                board.write_line(bad)
        self.assertEqual(len(sent), 1)


if __name__ == "__main__":
    unittest.main()
