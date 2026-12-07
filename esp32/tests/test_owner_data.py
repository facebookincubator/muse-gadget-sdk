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
"""An unpair or reset wipes the last owner's apps, files, offline clips, crash
dump and NVS records (a hand-set Muse server, VM and token, their opt-ins,
clock offset and HID keymap, a WG1200's card prompt, station fix and rain) on
every build (main/owner_data.c), with or without the Muse UI, apps, the avatar
or the offline queue: tests/owner_data_harness.c on a fake 16 MB Muse table and
NVS, once per build. Only those change; a failed erase or a power cut leaves the
mark the next image reads (one it can't read is a wipe owed), and the next boot
finishes the wipe. Files the avatar has mounted close at once and go at the next
boot; a full NVS still takes the marks, the apps' store's own included (its code
as it is). The wake word and photo notes stop at once; the passcode goes only
once the pairing has, Muse's Wi-Fi copy only with forgotten Wi-Fi."""

from __future__ import annotations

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

ROOT = Path(__file__).resolve().parent.parent

BUILDS = {
    "apps off": [],
    "apps on": ["CONFIG_MUSE_WASM_APPS"],
    "BLE audio": ["CONFIG_MUSE_GADGET_BLE_AUDIO"],
    "avatar": ["CONFIG_MUSE_AVATAR_SYNC"],
    "apps and avatar": ["CONFIG_MUSE_WASM_APPS", "CONFIG_MUSE_AVATAR_SYNC"],
    "WG1200": ["CONFIG_MUSE_BOARD_WXM_WG1200"],
    "Muse UI, wake word and photo notes": ["CONFIG_MUSE_ENABLED", "CONFIG_MUSE_WAKEWORD_ENABLE", "CONFIG_MUSE_PHOTO_NOTES"],
}

HEADERS = ["esp_log.h", "esp_partition.h", "nvs.h", "freertos/FreeRTOS.h", "freertos/task.h", "muse_apps.h",
           "mg_glue.h", "muse_avatar.h", "wg1200_weather.h", "muse_wakeword_glue.h", "muse_settings.h", "muse_clock.h"]


def define(path: str, name: str) -> str:
    """A string #define in a source file: the NVS names the apps' store and the offline queue read."""
    return re.search(rf'^#define {name} ("[^"]+")', (ROOT / path).read_text(), re.M).group(1)


def passcode_forget() -> str:
    """app.c's passcode_forget() as it is."""
    src = (ROOT / "main/app.c").read_text()
    start = src.index("static bool passcode_forget(const char *why) {")
    return src[start:src.index("\n}\n", start) + 3]


def store_marks() -> str:
    """muse_apps_store.c's mark as it is: its NVS names, the mark, its reader and forget_all."""
    src = (ROOT / "components/muse_apps/muse_apps_store.c").read_text()
    out = [m.group(0) for m in re.finditer(r'^#define NVS_(?:SPACE|FORGET) .*$', src, re.M)]
    for head in ("static bool forget_mark(", "static bool forget_marked(", "bool muse_apps_store_forget_all("):
        start = src.index(head)
        out.append(src[start:src.index("\n}\n", start) + 3])
    return "\n".join(out) + "\n"


class OwnerDataWipe(unittest.TestCase):
    def test_every_build_wipes_the_last_owners_partitions(self) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("C compiler not available")
        marks = [
            f"-DSTORE_NS={define('components/muse_apps/muse_apps_store.c', 'NVS_SPACE')}",
            f"-DSTORE_KEY={define('components/muse_apps/muse_apps_store.c', 'NVS_FORGET')}",
            f"-DQUEUE_NS={define('components/muse_gadget_ble/mg_ble.c', 'NVS_NS')}",
            f"-DQUEUE_KEY={define('components/muse_gadget_ble/mg_ble.c', 'NVS_QUEUE_WIPE')}",
            f"-DCORE_NS={define('main/owner_data.c', 'CORE_NS')}",
            f"-DHID_NS={define('components/muse_gadget_ble/mg_ble.c', 'NVS_NS')}",
            f"-DHID_KEY={define('components/muse_gadget_ble/mg_ble.c', 'NVS_HID_MAP')}",
            f"-DCORE_KEY={define('main/owner_data.c', 'CORE_KEY')}",
        ]
        for build, options in BUILDS.items():
            with self.subTest(build=build), tempfile.TemporaryDirectory() as tmp:
                stage = Path(tmp)
                for name in HEADERS:
                    (stage / name).parent.mkdir(parents=True, exist_ok=True)
                    (stage / name).write_text('#include "owner_data_fakes.h"\n')
                (stage / "sdkconfig.h").write_text("".join(f"#define {o} 1\n" for o in options))
                (stage / "apps_store_marks.inc").write_text(store_marks())
                (stage / "app_passcode_forget.inc").write_text(passcode_forget())
                exe = stage / "owner_data"
                built = subprocess.run(
                    [*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", *sanitizer_flags(), *marks,
                     "-include", str(ROOT / "tests/host_compat.h"),
                     "-I", tmp, "-I", str(ROOT / "tests"), "-I", str(ROOT / "main"), "-I", str(ROOT / "components/muse"),
                     str(ROOT / "main/owner_data.c"), str(ROOT / "components/muse/wg1200_card_prompt.c"),
                     str(ROOT / "components/muse/wg1200_station_gps.c"), str(ROOT / "tests/owner_data_harness.c"),
                     "-o", str(exe)],
                    capture_output=True, text=True)
                self.assertEqual(built.returncode, 0, built.stderr)
                for args in ([], ["lookup"], ["mounted"], ["boot"]):   # each its own run, as a boot is
                    ran = subprocess.run([str(exe), *args], capture_output=True, text=True, timeout=60,
                                         env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1"})
                    self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
                    self.assertTrue(ran.stdout.endswith("ok\n"), ran.stdout)
                    if not args and not options:
                        self.assertIn("a reset wipes apps=1 files=1 mg_queue=1", ran.stdout)


if __name__ == "__main__":
    unittest.main()
