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

"""A refused device token must not cost the device its Wi-Fi.

Runs app.c's real token refresh, refresh scheduler, unpair, reset and
boot-validation code against the real config_store.c
(link_token_refusal_harness.c), for both the Link and the Muse build: a 401 on
a refresh or mint unpairs, forgetting the saved Wi-Fi, and stops retrying; a
403 or a network failure keeps everything and backs off, also through
schedule_vm_auth_refresh(); every unpair (BLE, node.unpaired, device.unpair,
a boot finishing one) and the user's factory reset (5 s hold, Muse
menu/Settings) forget it, and only a failed setup's clean-up keeps the
network that setup saved; reboot in each state. A first
Wi-Fi setup (on_provision) on a Muse build forgets a Muse account set by hand
before it stores anything, so a cut before its commit or an update it takes
keeps none at boot, and auth_ok goes out only once the commit holds.
"""

from __future__ import annotations

import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from test_link_unpair_storage_contract import _function_body


ROOT = Path(__file__).resolve().parents[1]

FUNCTIONS = (
    "static int64_t jittered_us(",
    "static void note_access_token_fresh(",
    "static void auth_lock_take(",
    "static void auth_lock_give(",
    "static void count_vm_auth_refusal_unlocked(",
    "static void note_vm_credentials_refused(",
    "static bool vm_auth_backoff_active_unlocked(",
    "static void note_vm_credentials_accepted(",
    "static void setup_stage_set(",
    "static bool clear_setup_credentials(",
    "static bool setup_wipe_to_clean(",
    "static bool owner_data_forget_making_room(",
    "static bool setup_unpair_keeping_network(",
    "static void setup_fail_for_session(",
    "static bool finish_staged_commit(",
    "static void setup_committed(",
    "static bool commit_setup(",
    "static void stop_setup_ble(",
    "static bool complete_setup_and_stop_ble(",
    "static char *load_token_unlocked(",
    "static char *load_token(",
    "static bool store_token_pair_unlocked(",
    "static bool store_refreshed_pair_unlocked(",
    "static void store_pairing_username_unlocked(",
    "static bool setups_own_credentials(",
    "static void handle_device_token_revoked_unlocked(",
    "static void note_device_token_refused_unlocked(",
    "static void note_device_token_refresh_unanswered_unlocked(",
    "static void defer_unpair_after_revocation(",
    "static bool mint_and_store_device_tokens_unlocked(",
    "static bool accept_pairing_credentials(",
    "static bool migrate_legacy_auth_token_locked(",
    "static bool ensure_access_token_ready_with_gate_held(",
    "static int fetch_vms_with_refresh_with_gate_held(",
    "static config_device_key_state_t device_key_state(",
    "static void load_unbound_vm_choice(",
    "static config_device_key_state_t load_vm_binding(",
    "static void note_bound_vm_unavailable_with_gate_held(",
    "static void note_bound_vm_connected_with_gate_held(",
    "static bool connect_preferred_vm_with_gate_held(",
    "static void retry_bound_vm_if_due_with_gate_held(",
    "static cJSON *command_error(",
    "static cJSON *list_vms_with_gate_held(",
    "static void list_vms_task(",
    "static cJSON *list_vms_command(",
    "static void finish_vm_auth_refresh_task(",
    "static void vm_auth_refresh_task(",
    "static void schedule_vm_auth_refresh(",
    "static int vm_wake_refused_with_gate_held(",
    "static unsigned vm_wake_hash(",
    "static vm_wake_hold_t *vm_wake_hold(",
    "static int64_t vm_wake_limited_wait_us(",
    "static void vm_wake_task(",
    "static void on_vm_unreachable(",
    "static void finish_setup_reset_with_gate_held(",
    "static bool reset_setup_with_gate_held(",
    "static void queue_failed_reset(",
    "static bool forget_owner_unpaired(",
    "static bool boot_forget_owner(",
    "static unusable_setup_t unusable_setup_at_boot(",
    "static config_setup_t boot_setup_reading(",
    "static config_key_lookup_t boot_key(",
    "static bool open_setup_window(const char *reason) {",
    "static const char *paired_node_id(",
    "static bool resume_owner_reset_at_boot(",
    "static uint64_t token_digest(",
    "static bool refused_refresh_checked_locked(",
    "static void boot_finish_late(",
    "static void on_unpair(",
    "static bool reset_setup_checked(",
    "static bool reset_setup_from_control(",
    "static void note_reset_running(",
    "static void run_deferred_resets(",
    "static void on_button_long_press(",
    "static void reset_setup_task(",
    "void app_reset_setup_async(",
    "static void ws_unpaired_task(",
    "static bool save_setup_endpoints(",
    "static bool save_setup_vm(",
    "static bool store_device_key_binding(",
    "static void on_provision(",
    "static void muse_keep_vm_session(",
)


def _function(source: str, prefix: str) -> str:
    start = source.index(prefix)
    brace = source.index("{", start)
    return source[start:brace] + "{" + _function_body(source, prefix) + "}\n"


class LinkTokenRefusalTest(unittest.TestCase):
    def test_token_refusal_and_resets(self) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            self.skipTest("C compiler not available")
        app = (ROOT / "main/app.c").read_text()

        defines = "\n".join(m.group(0) for m in re.finditer(
            r"^#define (?:TOKEN_BUF_BYTES|VM_AUTH_REFRESH_\w+|BOUND_VM_RETRY_\w+|MUSE_VM_RETRY_\w+|LIST_VMS_BUDGET_MS|VM_WAKE_\w+|WIFI_CONNECT_TIMEOUT_MS|"
            r"SETUP_RESTART_DELAY_MS|PAIR_THEN_RESTART|SETUP_STOPS_BLE|TOKEN_PERIODIC_REFRESH_INTERVAL_US)\b(?:.*\\\n)*.*$",
            app, re.MULTILINE))
        defines += "\n" + re.search(
            r"^typedef enum \{[^}]*\} setup_reset_scope_t;$", app, re.MULTILINE
        ).group(0)
        defines += "\n" + re.search(
            r"^typedef struct \{[^}]*\} list_vms_request_t;$", app, re.MULTILINE
        ).group(0)
        defines += "\n" + re.search(
            r"^typedef enum \{[^}]*\} unusable_setup_t;$", app, re.MULTILINE
        ).group(0)
        defines += "\n" + re.search(
            r"^typedef enum \{[^}]*\} confirm_to_t;$", app, re.MULTILINE
        ).group(0)
        paths = "".join(_function(app, prefix)
                        for prefix in sorted(FUNCTIONS, key=app.index))
        app_run = _function_body(app, "void app_run(")
        boot = app_run[app_run.index("bool setup_complete = boot_setup_reading() == CONFIG_SETUP_DONE;"):]
        boot = boot.split("bool skip_boot_scan", 1)[0]
        # The boot's setup window while unset: what it opens and what it says (app_run()'s own branch).
        window = app_run[app_run.index("    if (!setup_complete && !config_setup_held()) {"):]
        window = window[:window.index("#if CONFIG_MUSE_BOOTGUARD && !CONFIG_MUSE_BOOTGUARD_BLE_REACHABLE")]
        # The heartbeat's deferred resets and Link's disconnected retry.
        heartbeat = app_run[app_run.index("while (1) {") + len("while (1) {"):]
        heartbeat = heartbeat.split("        // Runs on every heartbeat tick", 1)[0]

        with tempfile.TemporaryDirectory() as directory:
            generated = Path(directory)
            (generated / "app_defines.inc").write_text(defines + "\n")
            (generated / "app_token_paths.inc").write_text(paths)
            (generated / "app_boot_setup.inc").write_text(boot)
            (generated / "app_boot_window.inc").write_text(window)
            (generated / "app_heartbeat.inc").write_text(heartbeat)
            # gadget: a Muse Gadgets build's boot, whose setup needs the token proof's key too (app.c GADGET_PROOF).
            for name, muse, unpaired_wifi, proof in (("link", 0, 0, 0), ("muse", 1, 1, 0), ("gadget", 1, 1, 1)):
                with self.subTest(profile=name):
                    binary = generated / name
                    compiled = subprocess.run(
                        # config_store.c's TAG and the eFuse fake are only used by
                        # logging and NVS encryption, which link_fakes compile out.
                        [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-variable",
                         f"-DMUSE_BUILD={muse}", "-DCONFIG_HOMEHUB_DEVICE_KEY_AUTH=1",
                         f"-DWIFI_WITHOUT_PAIRING={unpaired_wifi}", f"-DGADGET_PROOF={proof}",
                         "-I", str(generated),
                         "-I", str(ROOT / "tests" / "link_fakes"),
                         "-I", str(ROOT / "main"),
                         str(ROOT / "tests" / "link_token_refusal_harness.c"),
                         str(ROOT / "main" / "config_store.c"),
                         str(ROOT / "main" / "device_key.c"),
                         str(ROOT / "tests" / "link_fakes" / "cJSON.c"),
                         "-o", str(binary)],
                        capture_output=True, text=True,
                    )
                    self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
                    ran = subprocess.run([str(binary)], capture_output=True, text=True)
                    self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)


if __name__ == "__main__":
    unittest.main()
