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

"""Run production BLE/remote OTA admission and callbacks under adversarial scheduling.

No firmware, network or device: the provider records a terminal callback so the
harness can replace pairing sessions, contend for the operation gate, and finish
an update independently of the worker that started it.
"""
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]


def function_source(source: str, signature: str) -> str:
    """The function starting at signature, through its closing brace."""
    start = source.index(signature)
    depth = 0
    for end in range(source.index("{", start), len(source)):
        if source[end] == "{":
            depth += 1
        elif source[end] == "}":
            depth -= 1
            if depth == 0:
                return source[start:end + 1]
    raise AssertionError(f"unclosed {signature}")


class BleOtaTest(unittest.TestCase):
    def test_worker_and_async_operation_lifetime(self):
        app = (ROOT / "main/app.c").read_text()
        ble = (ROOT / "main/ble_server.c").read_text()
        bridge_start = app.index("static ota_status_cb s_remote_ota_cb;")
        bridge_end = app.index("static bool restore_wifi_channel_hint", bridge_start)
        functions = app[bridge_start:bridge_end] + "\n" + "\n".join(function_source(app, signature) for signature in (
            "static bool start_wifi_join_ota_if_requested(",
            "static void ble_ota_status(const ota_event_t *ev, void *user) {",
            "static void on_ble_ota(",
        ))
        ota_args = re.search(r"typedef struct \{\n    char \*url;.*?\} ota_args_t;", ble, re.S).group()
        worker = function_source(ble, "static void ble_ota_task(")
        with tempfile.TemporaryDirectory() as name:
            tmp = Path(name)
            (tmp / "app_ota.inc").write_text(functions)
            (tmp / "ble_ota.inc").write_text(ota_args + "\n" + worker)
            binary = tmp / "ble-ota"
            flags = sanitizer_flags()
            compiled = subprocess.run([
                *shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-D_POSIX_C_SOURCE=200809L",
                "-Wall", "-Wextra", "-Werror", "-g", *flags,
                "-I", str(tmp), "-I", str(ROOT / "main"),
                str(ROOT / "tests/ble_ota_harness.c"), "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True,
                                 env={**os.environ, "ASAN_OPTIONS": "detect_leaks=1:abort_on_error=1",
                                      "UBSAN_OPTIONS": "halt_on_error=1"})
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)

    def test_dispatch_captures_generation_before_queuing(self):
        ble = (ROOT / "main/ble_server.c").read_text()
        dispatch = function_source(ble, "static void dispatch_command_ex(")
        ota = dispatch[dispatch.index('} else if (decrypted && strcmp(act, "device.ota")'):
                       dispatch.index('} else if (decrypted && strcmp(act, "unpair")')]
        self.assertLess(ota.index("a->session_generation = link_pairing_mark_provisioning_active()"),
                        ota.index("helper_task_create(ble_ota_task"))
        self.assertIn("a->session_generation == 0", ota)
        self.assertIn('ble_server_send_pairing_status("error_operation_in_progress", generation)', ota)
        self.assertIn("uint32_t session_generation", (ROOT / "main/ble_server.h").read_text())


if __name__ == "__main__":
    unittest.main()
