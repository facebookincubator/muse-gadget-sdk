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

    def test_keyed_device_connects_only_to_its_bound_vm(self) -> None:
        source = APP_C.read_text()
        connect = _function_body(source, "static bool connect_vm_target(")
        preferred = _function_body(source, "static bool connect_preferred_vm_with_gate_held(")
        app_run = _function_body(source, "void app_run(")

        # The last check before every noise_ctrl_connect, whichever path chose
        # the target. vm_find_bound() itself runs in link_vm_connect_harness.c.
        params = connect.index("if (!vm_connect_params(target, vm_id, sizeof(vm_id), &auth_token))")
        binding = connect.index("load_vm_binding(bound_vm_id, sizeof(bound_vm_id))")
        self.assertLess(params, binding)
        self.assertLess(binding, connect.index("noise_ctrl_connect("))
        refuse = _function_body(connect, "if (binding == CONFIG_DEVICE_KEY_UNUSABLE")
        self.assertIn("return false;", refuse)
        self.assertIn("strcmp(vm_id, bound_vm_id) != 0", connect)
        # No id the credentials are for (identity.h): no session under another, on any path (link.register itself
        # refuses too: test_link_device_description.py).
        unknown = connect.index("if (!paired_node_id()[0]) {")
        self.assertLess(unknown, connect.index("noise_ctrl_connect("))
        self.assertIn("return false;", _function_body(connect, "if (!paired_node_id()[0]) {"))

        unusable = _function_body(preferred, "if (binding == CONFIG_DEVICE_KEY_UNUSABLE)")
        self.assertIn("return false;", unusable)
        self.assertLess(preferred.index("if (binding == CONFIG_DEVICE_KEY_UNUSABLE)"),
                        preferred.index("fetch_vms_with_refresh_with_gate_held("))
        bound = _function_body(preferred, "if (binding == CONFIG_DEVICE_KEY_PRESENT) {")
        self.assertIn("target = vm_find_bound(vms, count, bound_vm_id);", bound)
        self.assertIn("note_bound_vm_unavailable_with_gate_held();", bound)
        self.assertNotIn("vm_find_default", bound)
        self.assertNotIn("vm_find_by_url", bound)
        self.assertNotIn("vm_url", bound)

        # A missing bound VM is retried with backoff from the heartbeat.
        maintenance = _function_body(
            app_run, 'if (wifi_mgr_is_connected() && config_is_provisioned()')
        self.assertIn("retry_bound_vm_if_due_with_gate_held();", maintenance)
        note = _function_body(source, "static void note_bound_vm_unavailable_with_gate_held(")
        self.assertIn("BOUND_VM_RETRY_MAX_INTERVAL_US", note)
        self.assertIn("interval * 2", note)
        retry = _function_body(source, "static void retry_bound_vm_if_due_with_gate_held(")
        # Re-armed before the attempt, so a failing fetch_vms cannot turn the
        # retry into a 5 s heartbeat loop.
        self.assertLess(
            retry.index("s_bound_vm_retry_at_us = armed"),
            retry.index("connect_preferred_vm_with_gate_held(0)"),
        )
        # Every setup wipe, including a failed keyed setup, drops a pending
        # retry, so it cannot fire against whatever pairing comes next.
        clear = _function_body(source, "static bool clear_setup_credentials(")
        self.assertIn("s_bound_vm_retry_at_us = 0;", clear)
        self.assertIn("s_bound_vm_retry_interval_us = BOUND_VM_RETRY_MIN_INTERVAL_US;", clear)
        self.assertLess(clear.index("s_bound_vm_retry_at_us = 0;"),
                        clear.index("config_clear_setup"))

    def test_keyed_device_refuses_vm_changes_but_still_lists(self) -> None:
        source = APP_C.read_text()
        handler = _function_body(source, "static cJSON *on_ws_command(")
        refuse = _function_body(source, "static cJSON *refuse_vm_change_if_bound(")
        list_vms = _function_body(source, "static cJSON *list_vms_with_gate_held(")

        # device_key_state(): the stored key's state, ABSENT in a build without device-key auth.
        self.assertIn("device_key_state() == CONFIG_DEVICE_KEY_ABSENT", refuse)
        self.assertIn('command_error("vm_bound"', refuse)
        for command, queue in (("device.set_vm", "queue_ws_control(WS_CONTROL_SET_VM"),
                               ("device.reset_vm", "queue_ws_control(WS_CONTROL_RESET_VM")):
            block = _function_body(handler, f'if (strcmp(command, "{command}") == 0)')
            self.assertLess(block.index("refuse_vm_change_if_bound()"), block.index(queue))
            self.assertIn("if (refused) return refused;", block)
        listing = _function_body(handler, 'if (strcmp(command, "device.list_vms") == 0)')
        self.assertNotIn("refuse_vm_change_if_bound", listing)
        self.assertIn("vm_entry_has_id(&vms[i], bound_vm_id)", list_vms)

    def test_muse_vm_credentials_respect_the_binding(self) -> None:
        source = APP_C.read_text()
        task = _function_body(source, "static void vm_credentials_task(")
        self.assertIn("binding == CONFIG_DEVICE_KEY_UNUSABLE", task)
        bound = _function_body(task, "if (binding == CONFIG_DEVICE_KEY_PRESENT) {")
        self.assertIn("vm_find_bound(vms, count, bound_vm_id)", bound)
        self.assertIn("vm_entry_has_id(target, req->want_vm)", bound)
        self.assertNotIn("vm_find_default", bound)


if __name__ == "__main__":
    unittest.main()
