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

"""The boot guard and the gadget watchdog.

Three boots in a row that never get healthy escape: to the ROM's download mode
with a USB host on the cable, else SAFE mode. Two crash resets turn Muse off
(SAFE mode, kept in NVS) until re-enabled or a new image boots. The decision
is pure C (muse_bootguard_core.c), run here through a small driver; the rest
checks that the BLE gadget builds have the guard and that SAFE mode keeps the recovery
tiers (BLE, the USB console, the button) and a way out without a phone.
"""

from __future__ import annotations

import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import re
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_child import run_child  # noqa: E402 (macOS's pipe deadlock on a driver's input: host_child.py)

ROOT = Path(__file__).resolve().parents[1]
COMP = ROOT / "components" / "muse_restart"

DRIVER = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "muse_bootguard.h"
#include "muse_restart.h"

/* One command a line: "boot <reason> <intentional> <usb_host> <can_download> <kept_off>",
 * "healthy", "stable", "lost" (a running boot went unreachable), "garbage" (what a power
 * loss leaves in RTC memory). Prints "mode why keep_off failed crashes lost" after each boot. */
int main(void)
{
    static muse_bootguard_rec_t rec;
    memset(&rec, 0xA5, sizeof(rec));
    char line[128];
    while (fgets(line, sizeof(line), stdin)) {
        if (!strncmp(line, "boot ", 5)) {
            int reason, intentional, host, dl, off;
            sscanf(line + 5, "%d %d %d %d %d", &reason, &intentional, &host, &dl, &off);
            muse_bootguard_in_t in = { .reason = reason, .intentional = intentional, .usb_host = host,
                                       .can_download = dl, .kept_off = off };
            muse_bootguard_out_t out = muse_bootguard_decide(&rec, &in);
            printf("%d %d %d %u %u %u\n", out.mode, out.why, out.keep_off, (unsigned)rec.failed, (unsigned)rec.crashes,
                   (unsigned)rec.lost);
        } else if (!strncmp(line, "healthy", 7)) {
            muse_bootguard_rec_healthy(&rec);
        } else if (!strncmp(line, "lost", 4)) {
            muse_bootguard_rec_lost(&rec);
        } else if (!strncmp(line, "stable", 6)) {
            muse_bootguard_rec_stable(&rec);
        } else if (!strncmp(line, "garbage", 7)) {
            memset(&rec, 0x5A, sizeof(rec));
        } else if (!strncmp(line, "button", 6)) {
            muse_bootguard_rec_button(&rec);   /* the key hold into SAFE asked for the next boot */
        } else if (!strncmp(line, "entry ", 6)) {
            /* "entry <down> <ms since boot>": the hold into SAFE (muse_bootguard_entry_step); prints "fired <0|1>";
             * "entry reset": a new boot's watch. */
            static muse_bootguard_hold_t e;
            if (!strncmp(line + 6, "reset", 5)) {
                memset(&e, 0, sizeof(e));
                continue;
            }
            if (!strncmp(line + 6, "early", 5)) {
                printf("early %d\n", e.released_early);   /* setup mode: held at power-on, let go early */
                continue;
            }
            int down;
            unsigned ms;
            sscanf(line + 6, "%d %u", &down, &ms);
            printf("fired %d\n", muse_bootguard_entry_step(&e, down, ms));
        } else if (!strncmp(line, "keys ", 5)) {
            /* "keys <down> <ms since boot>": SAFE's key (muse_bootguard_keys_step); prints "fired <0|1|2>". */
            static muse_bootguard_keys_t k;
            int down;
            unsigned ms;
            sscanf(line + 5, "%d %u", &down, &ms);
            printf("fired %d\n", muse_bootguard_keys_step(&k, down, ms));
        } else if (!strncmp(line, "hold ", 5)) {
            /* "hold <down> <ms>": the SAFE key hold (muse_bootguard_hold_step); prints "fired <0|1>". */
            static muse_bootguard_hold_t h;
            int down;
            unsigned ms;
            sscanf(line + 5, "%d %u", &down, &ms);
            printf("fired %d\n", muse_bootguard_hold_step(&h, down, ms));
        }
    }
    return 0;
}
"""

POWERON, SW, PANIC, TASK_WDT, WDT, DEEPSLEEP = 1, 3, 4, 6, 7, 8
NORMAL, SAFE, DOWNLOAD = 0, 1, 2


class BootGuardTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            raise unittest.SkipTest("C compiler not available")
        cls.tmp = tempfile.TemporaryDirectory()
        src = Path(cls.tmp.name) / "driver.c"
        src.write_text(DRIVER)
        cls.exe = Path(cls.tmp.name) / "driver"
        r = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(COMP / "include"),
                            str(src), str(COMP / "muse_bootguard_core.c"), str(COMP / "muse_restart_core.c"),
                            "-o", str(cls.exe)], text=True, capture_output=True)
        if r.returncode:
            raise AssertionError(r.stdout + r.stderr)

    @classmethod
    def tearDownClass(cls) -> None:
        cls.tmp.cleanup()

    def run_boots(self, *cmds: str) -> list[tuple[int, ...]]:
        r = run_child([str(self.exe)], input="".join(c + "\n" for c in cmds), text=True,
                      capture_output=True, check=True)
        return [tuple(int(x) for x in l.split()) for l in r.stdout.splitlines() if not l.startswith("fired")]

    def entries(self, *steps) -> list[int]:
        cmds = "".join("entry reset\n" if s == "reset" else f"entry {s[0]} {s[1]}\n" for s in steps)
        r = run_child([str(self.exe)], input=cmds, text=True, capture_output=True, check=True)
        return [int(l.split()[1]) for l in r.stdout.splitlines() if l.startswith("fired")]

    def early(self, *steps) -> int:
        cmds = "".join("entry reset\n" if s == "reset" else f"entry {s[0]} {s[1]}\n" for s in steps) + "entry early\n"
        r = run_child([str(self.exe)], input=cmds, text=True, capture_output=True, check=True)
        return [int(l.split()[1]) for l in r.stdout.splitlines() if l.startswith("early")][0]

    def test_setup_mode_is_the_key_held_at_power_on_and_let_go_early(self) -> None:
        # A board whose only key is its talk key takes a re-setup only in setup mode: the key pressed at power-on
        # (within the entry window, after the watch saw it up) and let go before the SAFE hold. A hold to SAFE, a
        # press begun after the window, and a key never pressed are not.
        self.assertEqual(self.early((0, 0), (1, 100), (1, 2000), (0, 2500)), 1)
        self.assertEqual(self.early((0, 0), (1, 100), (1, 9999), (0, 10099)), 1)
        self.assertEqual(self.early((0, 0), (1, 100), (1, 10100), (0, 10200)), 0)   # the SAFE hold
        self.assertEqual(self.early((0, 0), (1, 3001), (0, 3500)), 0)              # begun after the window
        self.assertEqual(self.early((1, 0), (1, 100), (0, 2000)), 0)               # held since before the watch
        self.assertEqual(self.early((0, 0), (0, 5000)), 0)

    def keys(self, *steps: tuple[int, int]) -> list[int]:
        cmds = "".join(f"keys {d} {ms}\n" for d, ms in steps)
        r = run_child([str(self.exe)], input=cmds, text=True, capture_output=True, check=True)
        return [int(l.split()[1]) for l in r.stdout.splitlines() if l.startswith("fired")]

    def holds(self, *steps: tuple[int, int]) -> list[int]:
        cmds = "".join(f"hold {d} {ms}\n" for d, ms in steps)
        r = run_child([str(self.exe)], input=cmds, text=True, capture_output=True, check=True)
        return [int(l.split()[1]) for l in r.stdout.splitlines() if l.startswith("fired")]

    @staticmethod
    def boot(reason: int, intentional: int = 0, host: int = 0, dl: int = 1, off: int = 0) -> str:
        return f"boot {reason} {intentional} {host} {dl} {off}"

    def test_power_on_is_a_fresh_start(self) -> None:
        out = self.run_boots(self.boot(POWERON), self.boot(SW), self.boot(SW))
        self.assertEqual([o[0] for o in out], [NORMAL, NORMAL, NORMAL])
        self.assertEqual(out[0][3:], (0, 0, 0))
        self.assertEqual(out[2][3], 2)   # two unplanned software restarts before healthy
        out = self.run_boots("garbage", self.boot(SW))   # RTC garbage after a power loss
        self.assertEqual(out[0][3:], (0, 0, 0))

    def test_a_flashers_reset_is_a_fresh_start(self) -> None:
        # board.sh boots a freshly flashed S3 with esptool's watchdog reset, which the chip reports
        # as a power-on (raw 0x01, measured on three S3 boards): a crash before it is forgotten,
        # so flashing the same build twice never adds up to two crashes.
        out = self.run_boots(self.boot(POWERON), "healthy", self.boot(PANIC), self.boot(POWERON), "healthy",
                             self.boot(PANIC), self.boot(POWERON))
        self.assertEqual([o[0] for o in out], [NORMAL] * 5)
        self.assertEqual(out[3][3:], (0, 1, 0))   # the second panic counts once: the reset forgot the first
        self.assertEqual(out[4][3:], (0, 0, 0))
        # Without the reset in between, two crashes do turn Muse off: real crash loops still count.
        out = self.run_boots(self.boot(POWERON), "healthy", self.boot(PANIC), "healthy", self.boot(PANIC))
        self.assertEqual(out[-1][0], SAFE)

    def test_three_failed_boots_escape(self) -> None:
        # Unhealthy boots (unplanned restarts out of a failure): the fourth boot escapes.
        boots = [self.boot(POWERON)] + [self.boot(SW)] * 3
        out = self.run_boots(*boots)
        self.assertEqual([o[0] for o in out], [NORMAL, NORMAL, NORMAL, SAFE])   # no USB host
        out = self.run_boots(*[self.boot(POWERON)] + [self.boot(SW, host=1)] * 3)
        self.assertEqual(out[-1][:2], (DOWNLOAD, 1))
        out = self.run_boots(*[self.boot(POWERON)] + [self.boot(SW, host=1, dl=0)] * 3)
        self.assertEqual(out[-1][0], SAFE)   # a chip without the download flag
        # The escape starts the count over: the next boots get three tries again.
        out = self.run_boots(*[self.boot(POWERON)] + [self.boot(SW)] * 4)
        self.assertEqual(out[-1][0], NORMAL)
        self.assertEqual(out[-1][3], 0)

    def test_healthy_and_planned_restarts_dont_count(self) -> None:
        out = self.run_boots(self.boot(POWERON), self.boot(SW), "healthy", self.boot(SW), self.boot(SW),
                             "healthy", self.boot(SW))
        self.assertEqual([o[0] for o in out], [NORMAL] * 5)
        out = self.run_boots(self.boot(POWERON), *[self.boot(SW, intentional=1)] * 5)
        self.assertEqual([o[3] for o in out], [0] * 6)   # muse_restart(): planned, never a failure
        # Turned off (deep sleep) and on again before healthy, again and again: never a failure
        out = self.run_boots(self.boot(POWERON), *[self.boot(DEEPSLEEP)] * 5)
        self.assertEqual([o[0] for o in out], [NORMAL] * 6)
        self.assertEqual([o[3] for o in out], [0] * 6)

    def test_two_crashes_turn_muse_off(self) -> None:
        out = self.run_boots(self.boot(POWERON), "healthy", self.boot(PANIC), "healthy", self.boot(TASK_WDT))
        self.assertEqual(out[1][:3], (NORMAL, 0, 0))
        self.assertEqual(out[2][:3], (SAFE, 2, 1))   # off, and kept off (NVS) by the caller
        # Kept off on later boots until re-enabled (the NVS flag the caller reads).
        out = self.run_boots(self.boot(POWERON, off=1))
        self.assertEqual(out[0][:2], (SAFE, 3))
        # Ten minutes up clears the crash count: a crash a day isn't a loop.
        out = self.run_boots(self.boot(POWERON), "stable", self.boot(PANIC), "stable", self.boot(WDT))
        self.assertEqual([o[0] for o in out], [NORMAL, NORMAL, NORMAL])

    def test_running_losses_escalate_across_healthy_boots(self) -> None:
        # Each boot gets healthy, then goes unreachable and restarts unmarked;
        # the failed-boot count never sees it, the lost count does: SAFE on the boot after the third.
        cycle = ["healthy", "lost", self.boot(SW)]
        out = self.run_boots(self.boot(POWERON), *cycle * 3)
        self.assertEqual([o[0] for o in out], [NORMAL, NORMAL, NORMAL, SAFE])
        self.assertEqual(out[-1][1], 4)          # MUSE_BOOT_WHY_LOST
        self.assertEqual([o[3] for o in out], [0, 0, 0, 0])   # never a failed boot
        # SAFE stays while the count stands (healthy alone doesn't clear it) ...
        out = self.run_boots(self.boot(POWERON), *cycle * 3, "healthy", self.boot(SW))
        self.assertEqual(out[-1][0], SAFE)
        # ... until a boot stays up 10 minutes; occasional losses with stable boots between don't add up.
        out = self.run_boots(self.boot(POWERON), *cycle * 3, "stable", self.boot(SW))
        self.assertEqual(out[-1][:2], (NORMAL, 0))
        out = self.run_boots(self.boot(POWERON), *(["healthy", "lost", self.boot(SW), "stable"] * 5), self.boot(SW))
        self.assertTrue(all(o[0] == NORMAL for o in out))
        # A power-on starts over.
        out = self.run_boots(self.boot(POWERON), *cycle * 2, "lost", self.boot(POWERON))
        self.assertEqual(out[-1][:2], (NORMAL, 0))

    def test_crash_kinds_count_alike(self) -> None:
        # Any two of panic, task, interrupt or other watchdog resets
        # within the stable time end in SAFE; two with ten minutes up between them don't.
        INT_WDT = 5
        kinds = (PANIC, TASK_WDT, INT_WDT, WDT)
        for a in kinds:
            for b in kinds:
                out = self.run_boots(self.boot(POWERON), "healthy", self.boot(a), "healthy", self.boot(b))
                self.assertEqual(out[2][:3], (SAFE, 2, 1), (a, b))
                out = self.run_boots(self.boot(POWERON), "stable", self.boot(a), "stable", self.boot(b))   # 11 min apart
                self.assertEqual([o[0] for o in out], [NORMAL, NORMAL, NORMAL], (a, b))
        # A software restart, a brownout or a plain reset between them isn't a crash.
        out = self.run_boots(self.boot(POWERON), "healthy", self.boot(PANIC), "healthy", self.boot(SW, intentional=1),
                             "healthy", self.boot(SW))
        self.assertEqual([o[0] for o in out], [NORMAL, NORMAL, NORMAL, NORMAL])
        self.assertEqual(out[-1][4], 1)   # the one crash, still counted

    def test_a_clean_boot_clears_the_count(self) -> None:
        # A power-on, or a boot that stays up the stable time, starts the count over: the next
        # crash alone isn't SAFE. (SAFE itself, once reached, stays until safe.off / >safe=0, a
        # new image or the key hold, kept in NVS by the caller.)
        out = self.run_boots(self.boot(POWERON), self.boot(PANIC), self.boot(POWERON), self.boot(TASK_WDT))
        self.assertEqual([o[0] for o in out], [NORMAL, NORMAL, NORMAL, NORMAL])
        out = self.run_boots(self.boot(POWERON), self.boot(PANIC), "stable", self.boot(TASK_WDT))
        self.assertEqual([o[0] for o in out], [NORMAL, NORMAL, NORMAL])

    def test_the_key_hold_leaves_safe(self) -> None:
        # 5 s of the key held (after it was seen up) fires once; 4.9 s doesn't; a key held since
        # before the watch (through the boot) doesn't count until it's let go; a release rearms it.
        self.assertEqual(self.holds((0, 0), (1, 100), (1, 5099), (1, 5100), (1, 9000)), [0, 0, 0, 1, 0])
        self.assertEqual(self.holds((0, 0), (1, 100), (1, 5000), (0, 5001)), [0, 0, 0, 0])   # 4.9 s
        self.assertEqual(self.holds((1, 0), (1, 6000), (1, 20000)), [0, 0, 0])               # held from boot
        self.assertEqual(self.holds((1, 0), (0, 10), (1, 20), (1, 5020)), [0, 0, 0, 1])
        self.assertEqual(self.holds((0, 0), (1, 0), (1, 5000), (0, 5050), (1, 6000), (1, 11000)), [0, 0, 1, 0, 0, 1])
        self.assertEqual(self.holds((0, 0xFFFFF000), (1, 0xFFFFF000), (1, 0x00000388)), [0, 0, 1])   # the clock wraps

    def test_the_key_hold_enters_safe(self) -> None:
        # The user's way into SAFE: the SAFE key seen up, pressed within 3 s of boot, held 10 s.
        self.assertEqual(self.entries((0, 100), (1, 2900), (1, 12899), (1, 12900), (1, 13000)), [0, 0, 0, 1, 0])
        # Released before 10 s (an ordinary long talk turn right after boot): never SAFE.
        self.assertEqual(self.entries((0, 100), (1, 1000), (1, 10999), (0, 11000), (1, 11500), (1, 22000)),
                         [0, 0, 0, 0, 0, 0])
        # A press begun after 3 s doesn't count, nor any later one this boot.
        self.assertEqual(self.entries((0, 100), (1, 3001), (1, 14000), (0, 14100), (1, 14200), (1, 30000)),
                         [0, 0, 0, 0, 0, 0])
        # Held (or stuck) since before boot: never, though it stays down; only a release and a fresh press count.
        self.assertEqual(self.entries((1, 0), (1, 10000), (1, 20000)), [0, 0, 0])
        self.assertEqual(self.entries((1, 0), (0, 500), (1, 600), (1, 10600)), [0, 0, 0, 1])

    def test_in_a_self_entered_safe_the_key_does_both(self) -> None:
        # A press begun in the window asks for the button SAFE at 10 s, and at 5 s it does NOT leave SAFE;
        # a press begun later leaves SAFE at 5 s (1 = enter, 2 = leave).
        self.assertEqual(self.keys((0, 100), (1, 2000), (1, 7100), (1, 11999), (1, 12000)), [0, 0, 0, 0, 1])
        self.assertEqual(self.keys((0, 100), (1, 4000), (1, 8999), (1, 9000)), [0, 0, 0, 2])

    def test_a_button_request_is_one_safe_boot(self) -> None:
        # The hold records the request, then a planned restart: that one boot is SAFE, cause button; the next
        # boot is the guard's own to decide again (normal here). A self-entered SAFE keeps its own cause.
        b = self.run_boots(self.boot(POWERON), "healthy", "button", self.boot(SW, intentional=1), "healthy",
                           self.boot(SW, intentional=1))
        self.assertEqual(b[1][:2], (SAFE, 5))   # MUSE_BOOT_WHY_BUTTON
        self.assertEqual(b[2][:2], (NORMAL, 0))
        c = self.run_boots(self.boot(POWERON), self.boot(PANIC), "healthy", self.boot(PANIC))
        self.assertEqual(c[-1][:2], (SAFE, 2))
        # A stuck key through two restarts: the first boot's watch never fires (no release), so the second boot
        # comes up normal, not SAFE.
        self.assertEqual(self.entries((1, 0), (1, 12000), "reset", (1, 0), (1, 12000)), [0, 0, 0, 0])
        d = self.run_boots(self.boot(POWERON), "healthy", self.boot(SW, intentional=1), "healthy",
                           self.boot(SW, intentional=1))
        self.assertEqual([x[0] for x in d], [NORMAL, NORMAL, NORMAL])


# The ESP-IDF headers muse_bootguard.c includes: empty here, muse_bootguard_nvs_harness.c has what it uses.
IDF_STAND_INS = ("esp_app_desc.h", "esp_attr.h", "esp_log.h", "esp_rom_sys.h", "esp_system.h", "esp_timer.h",
                 "freertos/FreeRTOS.h", "freertos/task.h", "nvs.h", "nvs_flash.h", "sdkconfig.h", "soc/soc_caps.h")


class BootGuardStorageFailureTest(unittest.TestCase):
    """muse_bootguard.c itself over an NVS whose set, erase or commit fails (tests/muse_bootguard_nvs_harness.c):
    a keep-off record that didn't reach storage, or didn't leave it, is reported, and the next boot does what
    storage holds."""

    @classmethod
    def setUpClass(cls) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            raise unittest.SkipTest("C compiler not available")
        cls.tmp = tempfile.TemporaryDirectory()
        idf = Path(cls.tmp.name) / "idf"
        for name in IDF_STAND_INS:
            (idf / name).parent.mkdir(parents=True, exist_ok=True)
            (idf / name).write_text("#pragma once\n")
        cls.exe = Path(cls.tmp.name) / "guard"
        r = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(idf), "-I", str(COMP),
                            "-I", str(COMP / "include"), str(ROOT / "tests" / "muse_bootguard_nvs_harness.c"),
                            str(COMP / "muse_bootguard_core.c"), "-o", str(cls.exe)], text=True, capture_output=True)
        if r.returncode:
            raise AssertionError(r.stdout + r.stderr)

    @classmethod
    def tearDownClass(cls) -> None:
        cls.tmp.cleanup()

    def drive(self, *cmds: str) -> list[list[str]]:
        r = run_child([str(self.exe)], input="".join(c + "\n" for c in cmds), text=True, capture_output=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return [line.split()[1:] for line in r.stdout.splitlines()]

    @staticmethod
    def boot(reason: int, intentional: int = 0) -> str:
        return f"boot {reason} {intentional}"

    def crashes(self) -> tuple[str, ...]:
        # Two crash resets: SAFE, and Muse kept off by a record for the running image.
        return (self.boot(POWERON), "healthy", self.boot(PANIC), "healthy", self.boot(PANIC))

    def test_a_keep_off_record_that_wasnt_saved_is_reported_and_not_kept(self) -> None:
        out = self.drive("image 1", *self.crashes(), self.boot(POWERON))
        self.assertEqual(out[-2], ["safe", "crashes", "0"])
        self.assertEqual(out[-1], ["safe", "kept_off", "0"])   # saved: off on the boots after
        for failing in ("set", "commit"):
            with self.subTest(failing=failing):
                *first, last = self.crashes()
                out = self.drive("image 1", *first, f"fail {failing}", last, "ok", self.boot(POWERON))
                self.assertEqual(out[-2][:2], ["safe", "crashes"])   # SAFE on this boot all the same
                self.assertGreater(int(out[-2][2]), 0, "the unsaved record goes unreported")
                self.assertEqual(out[-1], ["normal", "none", "0"])   # nothing kept off the next boot

    def test_a_new_images_erase_that_fails_is_reported_and_tried_again(self) -> None:
        # Another image boots while Muse is kept off: it runs, the record erased. The image that crashed comes
        # back on as well once the record is gone.
        out = self.drive("image 1", *self.crashes(), "image 2", self.boot(POWERON), "image 1", self.boot(POWERON))
        self.assertEqual(out[-2:], [["normal", "none", "0"], ["normal", "none", "0"]])
        for failing in ("erase", "commit"):
            with self.subTest(failing=failing):
                out = self.drive("image 1", *self.crashes(), "image 2", f"fail {failing}", self.boot(POWERON),
                                 "ok", self.boot(POWERON), "image 1", self.boot(POWERON))
                self.assertEqual(out[-3][:2], ["normal", "none"])   # the new image runs anyway
                self.assertGreater(int(out[-3][2]), 0, "the record left in storage goes unreported")
                self.assertEqual(out[-2], ["normal", "none", "0"])   # the next boot erases it
                self.assertEqual(out[-1], ["normal", "none", "0"])

    def test_a_reenable_that_didnt_reach_storage_is_a_failure(self) -> None:
        # Kept off; the key hold or a proven safe.off (reenable), or an unproven one, then the planned restart.
        kept = ("image 1", *self.crashes(), self.boot(POWERON))
        for word in ("reenable", "reenable_from 0"):
            with self.subTest(word=word):
                out = self.drive(*kept, word, self.boot(SW, intentional=1))
                self.assertEqual(out[-2], ["1", "0"])
                self.assertEqual(out[-1], ["normal", "none", "0"])
                for failing in ("erase", "commit"):
                    out = self.drive(*kept, f"fail {failing}", word, "ok", self.boot(SW, intentional=1))
                    self.assertEqual(out[-2][0], "0", f"{failing} failed, Muse reported on again")
                    self.assertGreater(int(out[-2][1]), 0, f"{failing} failed unreported")
                    self.assertEqual(out[-1][:2], ["safe", "kept_off"], failing)   # the record is still there

    def test_a_proven_reenable_clears_the_loss_count_when_storage_fails(self) -> None:
        # SAFE from running losses, nothing kept off: a proven safe.off whose NVS erase fails still reports the
        # failure, but the next boot is normal (the loss count cleared); an unproven one leaves the count.
        losses = ("image 1", self.boot(POWERON), *(["healthy", "lost", self.boot(SW)] * 3))
        for word, after in (("reenable", ["normal", "none"]), ("reenable_from 0", ["safe", "lost"])):
            with self.subTest(word=word):
                out = self.drive(*losses, "fail erase", word, "ok", self.boot(SW, intentional=1))
                self.assertEqual(out[-3][:2], ["safe", "lost"])
                self.assertEqual(out[-2][0], "0")
                self.assertEqual(out[-1][:2], after)

class WiringTest(unittest.TestCase):


    def test_guard_on_only_in_ble_gadget_builds(self) -> None:
        # Guard: every BLE gadget overlay has the crash guard (its SAFE recovery), and no overlay turns it off.
        for o in (ROOT / "devices").glob("sdkconfig.*"):
            text = o.read_text()
            if "CONFIG_MUSE_GADGET_BLE_AUDIO=y" in text or "CONFIG_MUSE_GADGET_BLE_STANDALONE=y" in text:
                self.assertIn("CONFIG_MUSE_BOOTGUARD=y\n", text, o.name)
            self.assertNotIn("CONFIG_MUSE_BOOTGUARD=n", text, o.name)
            self.assertNotIn("# CONFIG_MUSE_BOOTGUARD is not set", text, o.name)

    def test_download_mode_only_with_a_usb_host(self) -> None:
        # Download mode starts only with a USB host attached, never on a bare charger: the boot guard's escape is
        # firmware's only way into ROM download (the board's BOOT strap, and a power chip's own long press, stay
        # as they are). It asks for a host by its start-of-frame packets (a host sends one every millisecond once
        # it has the bus; a charger, VBUS alone, none) and sets the flag only for MUSE_BOOT_DOWNLOAD, which the
        # decision gives only with usb_host (BootGuardTest: no host, SAFE).
        # Guard: the one download entry is behind the decision's MUSE_BOOT_DOWNLOAD.
        src = (ROOT / "components" / "muse_restart" / "muse_bootguard.c").read_text()
        begin = src[src.index("muse_boot_mode_t muse_bootguard_begin(void)\n{"):]
        begin = begin[:begin.index("\n}\n")]
        self.assertEqual(src.count("DOWNLOAD_BOOT();"), 1)
        self.assertIn("if (out.mode == MUSE_BOOT_DOWNLOAD) {", begin[:begin.index("DOWNLOAD_BOOT();")])
        # No other firmware path writes the ROM's download flag.
        flags = ("FORCE_DOWNLOAD", "RTC_CNTL_OPTION1_REG", "chip_usb_set_persist_flags")
        for d in ("main", "components", "../xplat/mg_ble_core", "../xplat/muse_vstream"):   # the BLE core too
            self.assertTrue(any((ROOT / d).rglob("*.c")), f"{d}: nothing to scan")
            for f in (ROOT / d).rglob("*"):
                if f.suffix in (".c", ".cpp", ".h") and f.name != "muse_bootguard.c":
                    text = f.read_text(errors="ignore")
                    for flag in flags:
                        self.assertNotIn(flag, text, f)

    def test_boards_with_a_safe_key_read_it_raw(self) -> None:
        # The way into SAFE (and out of it) needs a key read without init. The BLE gadget boards have one; any board
        # that declares one reads it raw (no button poll, LVGL or touch); a board without one (or one listed here,
        # whose key a gadget can't read raw from the boot's start) recovers over USB.
        no_key = {
            "board_m5stack_core2.c": "touch buttons and PWR, which only the AXP192 sees",
            "board_m5stack_cores3.c": "PWR only, which only the AXP2101 sees",
            "board_waveshare_s3_lcd7.c": "BOOT (GPIO0) is on the RGB panel bus",
            "board_waveshare_s3_lcd128.c": "touch only",
        }
        gadgets = ("board_waveshare_s3_175c.c", "board_waveshare_c6_18.c", "board_esp_mosaico.c",
                   "board_m5stack_stopwatch.c", "board_sensecap_watcher.c")
        boards = ROOT / "components" / "muse" / "boards"
        for f in sorted(boards.glob("board_*.c")):
            src = f.read_text()
            if f.name in no_key:
                self.assertNotIn(".safe_key", src, f.name)
                continue
            if f.name in gadgets:
                self.assertIn(".safe_key = safe_key,", src, f.name)
            if ".safe_key" not in src:
                continue
            self.assertIn(".safe_key = safe_key,", src, f.name)
            k = src[src.index("static bool safe_key(void)"):]
            k = k[:k.index("\n}\n")]
            for absent in ("muse_gpio_button_poll", "lv_", "s_tp"):
                self.assertNotIn(absent, k, f.name)

    def test_safe_keeps_the_recovery_tiers(self) -> None:
        # Guard: SAFE on a build without musegadgets keeps Link quiet (SAFE_LINK_QUIET): register offers only
        # device.health, every other Link command is refused with safe_mode except the VM management ones (back to
        # setup), and the status LED shows the error state.
        app = (ROOT / "main" / "app.c").read_text()
        noise = (ROOT / "main" / "noise_control.cpp").read_text()
        reg = noise[noise.index("static char *build_register_json(void) {"):]
        reg = reg[:reg.index('cJSON_AddItemToObject(params, "commands_v2", commands);')]
        q = reg[reg.index("#if CONFIG_MUSE_BOOTGUARD_SAFE_LINK_QUIET"):]
        self.assertIn("if (muse_bootguard_mode() == MUSE_BOOT_SAFE) {", q)
        self.assertIn('strcmp(c->string, "device.health") != 0', q)
        ws = app[app.index("static cJSON *on_ws_command("):]
        ws = ws[:ws.index("#if CONFIG_HOMEHUB_BLE_COMMANDS")]
        self.assertIn("if (safe_mode_refuses(command)) {", ws)
        self.assertIn('return command_error("safe_mode",', ws)
        refuse = app[app.index("static bool safe_mode_refuses(const char *command) {"):]
        refuse = refuse[:refuse.index("\n}\n")]
        self.assertIn('{ "device.list_vms", "device.set_vm", "device.reset_vm", "device.unpair" }', refuse)
        self.assertIn("if (muse_bootguard_mode() != MUSE_BOOT_SAFE) return false;", refuse)
        for f in ("main/led_status.c", "main/epaper_status.c"):
            src = (ROOT / f).read_text()
            st = src[src.index("void led_status_set_state(led_state_t state) {"):]
            self.assertIn("if (muse_bootguard_mode() == MUSE_BOOT_SAFE) state = LED_STATE_ERROR;", st[:st.index("\n}\n")], f)

    def test_an_unproven_safe_off_leaves_safe_but_keeps_the_loss_count(self) -> None:
        # The Nordic UART's safe.off / safe=0 in SAFE (no token proof runs there) still leaves SAFE, the keep-off
        # record erased, but the running-loss count stays; the key hold (muse_bootguard_leave_safe), a proven word
        # and the USB console clear it. muse_bootguard_reenable_from() compiled from muse_bootguard.c over the core.
        bg = (COMP / "muse_bootguard.c").read_text()
        i = bg.index("bool muse_bootguard_reenable_from(bool trusted)")
        fn = bg[i:bg.index("\n}\n", i) + 3]
        src = ("#include <stdbool.h>\n#include <stdio.h>\n#include <string.h>\n#include \"muse_bootguard.h\"\n"
               "#define CONFIG_MUSE_BOOTGUARD 1\n#define TAG \"t\"\n#define ESP_LOGW(t, ...) ((void)0)\n"
               "#define ESP_LOGE(t, ...) ((void)0)\ntypedef int esp_err_t; typedef int nvs_handle_t;\n"
               "#define ESP_OK 0\n#define ESP_ERR_NVS_NOT_FOUND 0x1102\n#define NVS_READWRITE 1\n"
               "#define NVS_NS \"g\"\n#define NVS_OFF_KEY \"off\"\nstatic bool kept_off_flag;\n"
               "static esp_err_t nvs_open(const char *a, int m, nvs_handle_t *h) { (void)a; (void)m; *h = 1; return 0; }\n"
               "static esp_err_t nvs_erase_key(nvs_handle_t h, const char *k) { (void)h; (void)k;\n"
               "  esp_err_t r = kept_off_flag ? ESP_OK : ESP_ERR_NVS_NOT_FOUND; kept_off_flag = false; return r; }\n"
               "static esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return 0; }\n"
               "static void nvs_close(nvs_handle_t h) { (void)h; }\n"
               "static muse_bootguard_rec_t s_rec;\n" + fn +
               "static void lose(void) { memset(&s_rec, 0, sizeof(s_rec)); muse_bootguard_rec_lost(&s_rec);\n"
               "  muse_bootguard_rec_lost(&s_rec); kept_off_flag = true; }\n"
               "int main(void) {\n"
               "  lose(); bool a = muse_bootguard_reenable_from(false);\n"
               "  printf(\"%d %d %u\\n\", a, kept_off_flag, (unsigned)s_rec.lost);\n"
               "  lose(); bool b = muse_bootguard_reenable_from(true);\n"
               "  printf(\"%d %d %u\\n\", b, kept_off_flag, (unsigned)s_rec.lost);\n"
               "  return 0;\n}\n")
        with tempfile.TemporaryDirectory() as d:
            (Path(d) / "x.c").write_text(src)
            exe = Path(d) / "x"
            cc = shlex.split(os.environ.get("CC", "cc"))
            r = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(COMP / "include"),
                                str(Path(d) / "x.c"), str(COMP / "muse_bootguard_core.c"),
                                str(COMP / "muse_restart_core.c"), "-o", str(exe)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            out = subprocess.run([str(exe)], capture_output=True, text=True).stdout.splitlines()
        self.assertEqual(out[0].split(), ["1", "0", "2"])   # unproven: SAFE left (record gone), the count kept
        self.assertEqual(out[1].split(), ["1", "0", "0"])   # trusted: cleared, as before
        # Guard: the Nordic UART's SAFE console never takes the trusted word.
        glue = (ROOT / "main" / "mg_glue.c").read_text()
        sc = glue[glue.index("static bool safe_console(char *line) {"):]
        sc = sc[:sc.index("\n}\n")]
        self.assertNotIn("muse_bootguard_console_word(line", sc)

    def test_safe_declares_its_cause(self) -> None:
        # mgcommands.h Recovery: the key's SAFE is reason user (4); one the guard entered itself reports its
        # cause: boot_loop (1) after failed boots, crash_guard (2) after crash resets or running boots that kept
        # going unreachable, muse_guard (3) while Muse stays off from them. Compiled from mg_glue.c itself.
        glue = (ROOT / "main" / "mg_glue.c").read_text()
        i = glue.index("static uint8_t safe_reason(muse_boot_why_t why) {")
        fn = glue[i:glue.index("\n}\n", i) + 3]
        src = ('#include <stdint.h>\n#include <stdio.h>\n#include "mgcommands.h"\n#include "muse_bootguard.h"\n' + fn +
               "int main(void) {\n"
               "  printf(\"%d %d %d %d %d %d\\n\", safe_reason(MUSE_BOOT_WHY_BUTTON), safe_reason(MUSE_BOOT_WHY_FAILED_BOOTS),\n"
               "         safe_reason(MUSE_BOOT_WHY_LOST), safe_reason(MUSE_BOOT_WHY_CRASHES),\n"
               "         safe_reason(MUSE_BOOT_WHY_KEPT_OFF), safe_reason(MUSE_BOOT_WHY_NONE));\n"
               "  return 0;\n}\n")
        cc = shlex.split(os.environ.get("CC", "cc"))
        with tempfile.TemporaryDirectory() as t:
            (Path(t) / "r.c").write_text(src)
            exe = Path(t) / "r"
            r = subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT.parent / "protocols"),
                                "-I", str(COMP / "include"), str(Path(t) / "r.c"), "-o", str(exe)],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            out = subprocess.run([str(exe)], capture_output=True, text=True).stdout.split()
        self.assertEqual(out, ["4", "1", "2", "2", "3", "0"])


    def test_hang_words(self) -> None:
        # Guard: the watchdogs' hang words (a reset on purpose) are USB console only, never from
        # the Nordic UART.
        # Never from the Nordic UART: its console and bench input don't reach Link's console.
        mg = (ROOT / "main" / "mg_glue.c").read_text()
        for fn in ("static bool ble_console(", "static int ble_bench_input("):
            body = mg[mg.index(fn):]
            body = body[:body.index("\n}\n")]
            self.assertNotIn('"hang', body, fn)
            self.assertNotIn("sdk_token_console_command", body, fn)
        self.assertNotIn('"hang', (ROOT / "components" / "muse_gadget_ble" / "mg_unlock.c").read_text())
        # The Muse boards' USB console reaches it through Link's (glue_link_console), the
        # Link-only boards' directly.


if __name__ == "__main__":
    unittest.main()
