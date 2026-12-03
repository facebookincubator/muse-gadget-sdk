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
"""An unpair or reset wipes the last owner's apps, files and offline clips on
every build (main/owner_data.c), with or without apps, the avatar or the
offline queue: tests/owner_data_harness.c on a fake 16 MB Muse table, once per
build. Only those partitions change; a failed erase or a power cut leaves the
mark the next image reads, and the next boot finishes the wipe."""

from __future__ import annotations

import os
import re
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

BUILDS = {
    "apps off": [],
    "apps on": ["CONFIG_MUSE_WASM_APPS"],
    "BLE audio": ["CONFIG_MUSE_GADGET_BLE_AUDIO"],
    "avatar": ["CONFIG_MUSE_AVATAR_SYNC"],
    "apps and avatar": ["CONFIG_MUSE_WASM_APPS", "CONFIG_MUSE_AVATAR_SYNC"],
}

HEADERS = ["esp_log.h", "esp_partition.h", "nvs.h", "freertos/FreeRTOS.h", "freertos/task.h", "muse_apps.h",
           "mg_glue.h"]


def define(path: str, name: str) -> str:
    """A string #define in a source file: the NVS names the apps' store and the offline queue read."""
    return re.search(rf'^#define {name} ("[^"]+")', (ROOT / path).read_text(), re.M).group(1)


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
        ]
        for build, options in BUILDS.items():
            with self.subTest(build=build), tempfile.TemporaryDirectory() as tmp:
                stage = Path(tmp)
                for name in HEADERS:
                    (stage / name).parent.mkdir(parents=True, exist_ok=True)
                    (stage / name).write_text('#include "owner_data_fakes.h"\n')
                (stage / "sdkconfig.h").write_text("".join(f"#define {o} 1\n" for o in options))
                exe = stage / "owner_data"
                built = subprocess.run(
                    [*cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", *marks,
                     "-I", tmp, "-I", str(ROOT / "tests"), "-I", str(ROOT / "main"),
                     str(ROOT / "main/owner_data.c"), str(ROOT / "tests/owner_data_harness.c"), "-o", str(exe)],
                    capture_output=True, text=True)
                self.assertEqual(built.returncode, 0, built.stderr)
                ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60,
                                     env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0:halt_on_error=1"})
                self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
                self.assertTrue(ran.stdout.endswith("ok\n"), ran.stdout)
                apps_off = "CONFIG_MUSE_WASM_APPS" not in options
                if apps_off and "CONFIG_MUSE_AVATAR_SYNC" not in options:
                    self.assertIn("a reset wipes apps=1 files=1", ran.stdout)


if __name__ == "__main__":
    unittest.main()
