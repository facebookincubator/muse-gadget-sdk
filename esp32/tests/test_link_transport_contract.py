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

from __future__ import annotations

import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
APP_C = ROOT / "main" / "app.c"
NOISE_CONTROL_CPP = ROOT / "main" / "noise_control.cpp"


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


class LinkTransportContractTest(unittest.TestCase):
    def test_control_registers_link_and_maps_session_failures(self) -> None:
        register = _function_body(NOISE_CONTROL_CPP.read_text(), "static char *build_register_json(")
        # Management commands remain handled by on_ws_command, but are not
        # advertised in the registration schema.
        for command in ("device.unpair", "device.list_vms", "device.set_vm",
                        "device.reset_vm", "device.set_wifi", "device.set_auth"):
            self.assertNotIn(f'"{command}"', register)

    def test_websocket_control_commands_run_outside_ble(self) -> None:
        handler = _function_body(APP_C.read_text(), "static cJSON *on_ws_command(")
        # Wi-Fi credentials and the auth token are never set over the VM's control channel.
        self.assertNotIn('strcmp(command, "device.set_wifi")', handler)
        self.assertNotIn('strcmp(command, "device.set_auth")', handler)


if __name__ == "__main__":
    unittest.main()
