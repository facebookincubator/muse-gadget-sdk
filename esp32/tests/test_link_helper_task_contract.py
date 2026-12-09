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

import re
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


if __name__ == "__main__":
    unittest.main()
