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

"""Setup tasks whose stacks may live in PSRAM pair creation with deletion.

A task created WithCaps keeps its stack and TCB after a plain vTaskDelete(),
so every exit and cancellation goes through helper_task_delete(). The stacks
go to PSRAM only where flash writes leave the cache on: provisioning writes
NVS, which asserts on a PSRAM stack otherwise.
"""

from __future__ import annotations

import os
import re
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
APP_C = ROOT / "main" / "app.c"
BLE_SERVER_C = ROOT / "main" / "ble_server.c"


def _function_body(source: str, signature: str) -> str:
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    for i in range(brace, len(source)):
        if source[i] == "{":
            depth += 1
        elif source[i] == "}":
            depth -= 1
            if depth == 0:
                return source[brace + 1 : i]
    raise AssertionError(f"could not find end of {signature}")


def _strip_comments(source: str) -> str:
    source = re.sub(r"/\*.*?\*/", "", source, flags=re.S)
    return re.sub(r"//[^\n]*", "", source)


class HelperTaskContractTest(unittest.TestCase):

    def test_every_helper_task_exit_and_cancel_uses_helper_task_delete(self) -> None:
        app = _strip_comments(APP_C.read_text())
        ble = _strip_comments(BLE_SERVER_C.read_text())

        started = {
            (APP_C.name, name)
            for name in re.findall(r"helper_task_create\(\s*(\w+)\s*,", app)
            if name != "task"
        }
        started |= {
            (BLE_SERVER_C.name, name)
            for name in re.findall(r"helper_task_create\(\s*(\w+)\s*,", ble)
        }
        self.assertIn((APP_C.name, "scan_refresh_task"), started)
        self.assertIn((APP_C.name, "confirm_timeout_task"), started)
        self.assertIn((BLE_SERVER_C.name, "provision_task"), started)

        sources = {APP_C.name: app, BLE_SERVER_C.name: ble}
        for file_name, name in sorted(started):
            body = _function_body(sources[file_name], f"static void {name}(void *arg) {{")
            self.assertIn("helper_task_delete(NULL);", body, f"{name} must free its WithCaps stack")
            self.assertNotIn("vTaskDelete(", body, f"{name} leaks a WithCaps stack")
            self.assertNotRegex(body, r"\breturn\s*;", f"{name} exits without deleting itself")

    def test_a_helper_ending_itself_never_allocates(self) -> None:
        # With PSRAM stacks, a helper's own end must allocate nothing: a WithCaps task deleting itself has ESP-IDF
        # create a cleanup task in internal RAM and abort() when it can't, which a BLE peer could bring about before
        # setup is confirmed by pinning internal RAM. It hands itself to the timer service task instead.
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("C compiler not available")
        with tempfile.TemporaryDirectory() as tmpdir:
            binary = Path(tmpdir) / "helper_task_harness"
            build = subprocess.run(
                [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1",
                 "-DCONFIG_HOMEHUB_SETUP_TASKS_IN_PSRAM=1", "-DCONFIG_SPIRAM_FETCH_INSTRUCTIONS=1",
                 "-DCONFIG_SPIRAM_RODATA=1",
                 "-I", str(ROOT / "tests" / "helper_task_fakes"), "-I", str(ROOT / "main"),
                 str(ROOT / "tests" / "helper_task_harness.c"), "-o", str(binary)],
                text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            )
            self.assertEqual(build.returncode, 0, build.stdout + build.stderr)
            run = subprocess.run([str(binary)], text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertEqual(run.stdout.strip(), "ok")

    def test_tasks_an_unpaired_peer_can_start_never_self_delete_with_caps(self) -> None:
        # These start on requests any central can repeat before setup is confirmed (a rejected encrypted record, a
        # subscribe, get_device_info, a handshake's pairing_ready and client_finished): plain tasks, whose creation
        # just fails when internal RAM is short, so a burst of them never holds PSRAM stacks.
        ble = _strip_comments(BLE_SERVER_C.read_text())
        for task, name in (("delayed_disconnect_task", "ble_dc"), ("client_connected_task", "ble_conn"),
                           ("device_info_task", "devinfo"), ("pairing_ready_task", "pair_ready"),
                           ("pairing_client_finished_task", "pair_confirm")):
            with self.subTest(task=task):
                self.assertRegex(ble, rf'\bxTaskCreate\(\s*{task}\s*,\s*"{name}"')
                self.assertNotRegex(ble, rf"helper_task_create\(\s*{task}\b")
                body = _function_body(ble, f"static void {task}(void *arg) {{")
                self.assertIn("vTaskDelete(NULL);", body)
                self.assertNotIn("helper_task_delete(", body)


if __name__ == "__main__":
    unittest.main()
