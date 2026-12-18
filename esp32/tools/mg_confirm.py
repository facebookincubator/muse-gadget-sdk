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

"""Confirm a gadget's Muse Link setup over its serial console, for automated tests.

    python3 tools/mg_confirm.py PORT                  wait for "@pair.pending", answer
                                                      ">pair.confirm", exit 0 once confirmed
    python3 tools/mg_confirm.py PORT --count 0 --secs 1800 --log console.log
                                                      keep answering every setup for 30 min,
                                                      saving the console
    python3 tools/mg_confirm.py PORT --now            confirm the setup waiting right now (within --secs)

Setup over Muse Link (protocols/README.md, Gadget setup over Muse Link) waits
for one press of the gadget's button or one tap on its Confirm after
confirm_required (a set-up gadget's re-setup never by the talk key outside its
setup mode). On a test rig
nobody is there to press it, so the firmware takes the press over the USB
serial console:

- ESP32 boards with the Muse UI (components/muse, every musegadgets build)
  built for the bench (MUSE_BENCH=1, CONFIG_MUSE_PAIR_CONFIRM_CONSOLE): the
  console line ">pair.confirm".
- The Zephyr gadget's bench build (zephyr/overlay-bench.conf): the same line.
- ESP32 boards without the Muse UI (a Link setup) in a dev build with
  CONFIG_HOMEHUB_PAIR_CONFIRM_CONSOLE: the same line, as the setup button's
  short press.

All print "@pair.pending" when a confirmation starts waiting, and answer
">pair.confirm" with "@pair.confirm confirmed", or "@pair.confirm none" if
nothing was waiting (never push-to-talk). All answer "@pair.confirm
consumed" when the press was taken but confirmed nothing (the prompt not on
show yet; on the first two also a dark screen it woke or a takeover's hello
still being answered, where a Link setup answers "none" instead), and the
press is tried again until the prompt's deadline, the phone's 60 s
from when its "@pair.pending" arrived, or --secs, whichever comes first: a
later answer never moves it, nor does a marker read while another
confirmation ran. A press with no answer within 2 s is sent again only
once the console has been quiet for QUIET_S: a slow console's late answer
is that press's, and the next press never lands on a setup that came up
meanwhile. A marker printed before the "confirmed" that answers it
(a takeover's prompt put up again), read with that answer or before it, is that
confirmation's. A release build of the first two answers
"@pair.confirm disabled": only the button confirms there; a board without the Muse UI
built without the option doesn't answer. The console is the USB cable, so
this asks for the same physical access as the button.

The port is opened without touching DTR or RTS (an ESP32's USB serial resets
on some transitions) and reopened if the board restarts. The Muse app or
`tools/mg_ble_client.py setup` drives the other side; on a host where one
process can't have both Bluetooth and the serial port (a sandboxed agent),
run this one on its own. `mg_ble_client.py setup --confirm-serial PORT` does
both in one process where it can.
"""

from __future__ import annotations

import argparse
import os
import sys
import termios
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import redact  # noqa: E402  (tools/redact.py: the console log never keeps a secret)

PENDING = b"@pair.pending"
COMMAND = b">pair.confirm\n"
CONFIRMED = b"@pair.confirm confirmed"
CONSUMED = b"@pair.confirm consumed"
NONE = b"@pair.confirm none"
DISABLED = b"@pair.confirm disabled"
# How long a setup prompt waits for its press: the phone's give-up time (pairing_ready's confirm_timeout_seconds).
CONFIRM_TIMEOUT_S = 60.0
# How long the console must stay silent, after a press's answer is overdue, before the press is sent again.
QUIET_S = 1.0


class Line(bytes):
    """A console line, and when it arrived (time.monotonic()): a line read again later (Console.unread) keeps it."""

    at: float

    def __new__(cls, data: bytes, at: float):
        line = super().__new__(cls, data)
        line.at = at
        return line


class ConfirmDisabled(RuntimeError):
    """The firmware doesn't take the console's press (not a bench build)."""

    def __init__(self):
        super().__init__("this build doesn't confirm setup over the console (\"@pair.confirm disabled\"): "
                         "build it for the bench (ESP32: MUSE_BENCH=1, CONFIG_MUSE_PAIR_CONFIRM_CONSOLE; Zephyr: "
                         "overlay-bench.conf, CONFIG_MG_AUTOMATION), or confirm on the gadget")


class Console:
    """A serial console at 115200 8N1 that never changes DTR or RTS."""

    def __init__(self, port: str, log: str | None = None, echo=None):
        self.port = port
        self.fd: int | None = None
        # The saved console: private (an existing file too), and with any secret a line carries masked.
        self.log = None
        if log:
            fd = os.open(log, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o600)
            os.fchmod(fd, 0o600)
            self.log = os.fdopen(fd, "ab", buffering=0)
        self.echo = echo
        self.lines: list[bytes] = []   # read but not taken yet (unread): the next read_lines returns them first
        self._partial = b""

    def _open(self) -> bool:
        try:
            fd = os.open(self.port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        except OSError:
            return False
        try:
            a = termios.tcgetattr(fd)
            a[0] = 0
            a[1] = 0
            a[2] = (a[2] & ~(termios.HUPCL | termios.CSIZE | termios.PARENB | termios.CSTOPB)) \
                | termios.CS8 | termios.CLOCAL | termios.CREAD
            a[3] = 0
            a[4] = a[5] = termios.B115200
            termios.tcsetattr(fd, termios.TCSANOW, a)
        except termios.error:
            pass   # a pty in tests; a real port takes the settings
        self.fd = fd
        return True

    def close(self) -> None:
        self._close_port()
        if self.log:
            if self._partial:
                self.log.write(redact.redact_bytes(self._partial))
            self.log.close()
            self.log = None

    def _close_port(self) -> None:
        if self.fd is not None:
            os.close(self.fd)
            self.fd = None

    def unread(self, lines: list[Line]) -> None:
        """Hand lines back for the next read_lines (already logged and echoed, and with their arrival times)."""
        self.lines = list(lines) + self.lines

    def read_lines(self, wait: float = 0.05) -> list[Line]:
        """Whole lines read since the last call, each with when it arrived; waits up to `wait` for some."""
        if self.lines:
            lines, self.lines = self.lines, []
            return lines
        if self.fd is None and not self._open():
            time.sleep(wait)
            return []
        try:
            chunk = os.read(self.fd, 4096)
        except BlockingIOError:
            time.sleep(wait)
            return []
        except OSError:
            self._close_port()   # unplugged or restarting: reopen on the next read
            return []
        if not chunk:
            self._close_port()   # end of file: the port hung up (unplugged, re-enumerated); reopen on the next read
            time.sleep(wait)
            return []
        now = time.monotonic()
        data = self._partial + chunk
        *whole, self._partial = data.split(b"\n")
        lines = [Line(ln.rstrip(b"\r"), now) for ln in whole]
        for ln in lines:
            if self.log or self.echo:
                shown = redact.redact_bytes(ln)
                if self.log:
                    self.log.write(shown + b"\n")
                if self.echo:
                    self.echo(shown)
        return lines

    def send(self, data: bytes) -> bool:
        if self.fd is None and not self._open():
            return False
        try:
            os.write(self.fd, data)
            return True
        except OSError:
            self._close_port()
            return False


def _left(end: float) -> float:
    """The time from now until `end` (a time.monotonic() value), never below 0: `end` may pass between a loop's check
    and the wait it computes."""
    return max(0.0, end - time.monotonic())


def answer(console: Console, timeout: float, end: float | None = None) -> str | None:
    """Send ">pair.confirm"; the answer, "confirmed", "consumed" (taken, but it
    confirmed nothing) or "none", or None for no answer. Raises
    ConfirmDisabled if the build doesn't take the line. With no answer within
    `timeout`, and an `end` (a time.monotonic() value) past it, the console is
    read on, sending nothing, until it has been quiet for QUIET_S or `end`: a
    slow console's late answer is this press's, never the next one's. Every
    "@pair.pending" read meanwhile, in the answer's own read too, goes back to
    the console for its next read, so a new prompt is never lost behind an
    answer; but one the console printed before a "confirmed" is the prompt that
    press confirmed (a takeover's put up again), and goes with it."""
    if not console.send(COMMAND):
        return None
    window = time.monotonic() + timeout
    end = window if end is None else max(window, end)
    last = window   # quiet is counted once the answer's own window is over
    pending: list[Line] = []
    result = None
    try:
        while result is None:
            now = time.monotonic()
            if now >= end or (now >= window and now - last >= QUIET_S):
                break
            lines = console.read_lines(min(0.05, _left(end)))
            if lines:
                last = max(last, time.monotonic())
            for ln in lines:
                if PENDING in ln:
                    pending.append(ln)
                elif result is not None:
                    continue
                elif CONFIRMED in ln:
                    pending.clear()   # printed before it: the prompt this press confirmed
                    result = "confirmed"
                elif CONSUMED in ln:
                    result = "consumed"
                elif NONE in ln:
                    result = "none"
                elif DISABLED in ln:
                    raise ConfirmDisabled()
        return result
    finally:
        console.unread(pending)


def _confirm(console: Console, deadline: float, until_none: bool, tries: float | None = None) -> str | None:
    """Answer until confirmed or `deadline`, a time.monotonic() value fixed when
    the prompt arrived (the phone's CONFIRM_TIMEOUT_S from then, or the caller's
    own end, whichever comes first): no answer moves it. With until_none, stop at
    the first "none" (nothing waits any more); else retry "none" for `tries`
    seconds, until a press is taken but confirms nothing ("consumed": a prompt
    waits), then press again till the deadline or a "none" that says it's over."""
    none_end = deadline if until_none or tries is None else min(deadline, time.monotonic() + tries)
    result = None
    waiting = False
    while time.monotonic() < (deadline if waiting else none_end):
        end = deadline if waiting else none_end
        result = answer(console, min(2.0, _left(end)), end)
        if result == "confirmed" or (result == "none" and (until_none or waiting)):
            break
        waiting = waiting or result == "consumed"
        end = deadline if waiting else none_end
        time.sleep(min(0.3, _left(end)))
    return result


def confirm_now(port: str, tries: float = 5.0, log: str | None = None, secs: float | None = None) -> bool:
    """Confirm the setup waiting now, retrying "none" for `tries` seconds (the
    firmware notices confirm_required a moment after the client sees it) and
    "consumed" until the prompt's deadline (it shows a moment after that), never
    past `secs` from now if given. The deadline counts from now: the phone's
    CONFIRM_TIMEOUT_S began when it saw confirm_required, before it called this."""
    deadline = time.monotonic() + CONFIRM_TIMEOUT_S
    if secs is not None:
        deadline = min(deadline, time.monotonic() + secs)
    console = Console(port, log)
    try:
        return _confirm(console, deadline, until_none=False, tries=tries) == "confirmed"
    finally:
        console.close()


def _say(message: str) -> None:
    print(message, flush=True)   # live, even into a file


def watch(port: str, count: int, secs: float, log: str | None = None, out=_say) -> int:
    """Answer each "@pair.pending" until `count` confirmations (0: any number) or `secs`."""
    console = Console(port, log)
    done = 0
    end = time.monotonic() + secs
    try:
        while time.monotonic() < end:
            for ln in console.read_lines(min(0.05, _left(end))):
                if PENDING not in ln:
                    continue
                # The prompt arrived with this line, maybe while another confirmation ran: its press waits the phone's
                # CONFIRM_TIMEOUT_S from then, never past --secs.
                deadline = min(ln.at + CONFIRM_TIMEOUT_S, end)
                if time.monotonic() >= deadline:
                    out("setup was waiting, but its prompt was over before it could be answered")
                    continue
                try:
                    result = _confirm(console, deadline, until_none=True)
                except ConfirmDisabled as e:
                    out(str(e))
                    return 2
                if result == "confirmed":
                    done += 1
                    out(f"confirmed setup ({done})")
                    if count and done >= count:
                        return 0
                    # The rest of this read came in before the press went out: a marker in it (a takeover's prompt
                    # put up again) was printed before the "confirmed", so it's this confirmation's, not a new prompt.
                    break
                else:
                    out("setup was waiting, but the confirmation didn't take: "
                        + {"none": "nothing pending", "consumed": "the press confirmed nothing"}.get(
                            result, "no answer"))
        return 0 if count == 0 else 1
    finally:
        console.close()


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("port", help="the gadget's serial console, e.g. /dev/cu.usbmodem1101")
    ap.add_argument("--count", type=int, default=1, help="confirmations to make before exiting (0: no limit)")
    ap.add_argument("--secs", type=float, default=120.0, help="give up (or, with --count 0, stop) after this long")
    ap.add_argument("--now", action="store_true", help="confirm the setup waiting now, without waiting for @pair.pending")
    ap.add_argument("--log", help="append everything the console prints to this file")
    args = ap.parse_args(argv)
    if args.now:
        try:
            ok = confirm_now(args.port, log=args.log, secs=args.secs)
        except ConfirmDisabled as e:
            print(e)
            return 2
        print("confirmed setup" if ok else "nothing to confirm")
        return 0 if ok else 1
    rc = watch(args.port, args.count, args.secs, args.log)
    if rc:
        print(f"no setup confirmed within {args.secs:.0f} s")
    return rc


if __name__ == "__main__":
    sys.exit(main())
