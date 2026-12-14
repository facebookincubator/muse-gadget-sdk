#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates.
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
# http://www.apache.org/licenses/LICENSE-2.0
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

import os
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class OwnerResetTest(unittest.TestCase):
    def test_power_cuts_and_nvs_failures(self):
        app = (ROOT / "main/app.c").read_text()
        run = app[app.index("void app_run(void)"):]
        # Execute the real early boot wiring, not a hand-written approximation.
        start = run.index("    config_store_init();")
        end = run.index("    identity_init();") + len("    identity_init();")
        boot = run[start:end]
        self.assertLess(boot.index("resume_owner_reset_at_boot()"),
                        boot.index("wifi_known_init()"))
        # Before a gadget's re-provisioning journal could restore what it erases.
        self.assertLess(boot.index("resume_owner_reset_at_boot()"),
                        boot.index("recover_cut_resetup(&rolled_back)"))
        # That step itself, as app.c has it (the Wi-Fi copies first, then the store's record).
        head = "static bool resume_owner_reset_at_boot(void) {"
        resume = app[app.index(head):]
        resume = resume[:resume.index("\n}\n") + 3]
        self.assertIn("config_resume_owner_reset_forgetting(owner_data_forget_wifi_copies)", resume)
        self.assertNotIn("abort()", boot)
        self.assertNotIn("esp_restart()", boot)
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            (tmp / "owner_reset_boot.inc").write_text(
                resume + "static void boot_storage(void) {\n" + boot + "\n}\n")
            binary = tmp / "owner_reset"
            command = [*shlex.split(os.environ.get("CC", "cc")), "-std=c11",
                       "-Wall", "-Wextra", "-Werror", "-Wno-unused-variable",
                       "-I", str(tmp), "-I", str(ROOT / "tests/link_fakes"),
                       "-I", str(ROOT / "main"),
                       str(ROOT / "tests/owner_reset_harness.c"),
                       str(ROOT / "main/device_key.c"),
                       str(ROOT / "tests/link_fakes/cJSON.c"), "-o", str(binary)]
            compiled = subprocess.run(command, capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            print(result.stdout.strip())


if __name__ == "__main__":
    unittest.main()
