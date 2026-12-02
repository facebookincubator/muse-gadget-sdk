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

"""Node ids.

Every build of the SDK offers node_id gadget-XXXXXX to a new setup (the same
six hex digits as the BLE name) and stores it with its tokens (and K); the
Home Link product's build (MUSE_NODE_ID_PREFIX "homelink") offers
homelink-XXXXXX. A device set up earlier keeps its stored id until a setup
commits a new one. Credentials stored without an id were issued for
homelink-XXXXXX: the Home Link build keeps them, every other build clears
them at boot so the device is set up again.
"""

from __future__ import annotations

import os
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
BUILD_TOKEN = "mgst_" + "A" * 43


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
                return source[brace:i + 1]
    raise AssertionError(f"unterminated {signature}")


class NodeIdHarnessTest(unittest.TestCase):
    def run_harness(self, gadget: bool, home_link: bool = False) -> str:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            raise unittest.SkipTest("C compiler not available")
        defines = [
            f'-DCONFIG_GADGET_SDK_TOKEN="{BUILD_TOKEN}"',
            '-DCONFIG_HOMEHUB_BLE_NAME_PREFIX="MuseGadget"',
            '-DCONFIG_HOMEHUB_BLE_NAME_SUFFIX=""',
            '-DCONFIG_HOMEHUB_BLE_PRODUCT_CODE=""',
        ]
        if gadget:
            defines += ["-DGADGET_BUILD", "-DCONFIG_MUSE_GADGET_BLE_AUDIO=1"]
        if home_link:
            # The product's own definition (docs/product-integration.md).
            defines += ["-DHOME_LINK", '-DMUSE_NODE_ID_PREFIX="homelink"']
        with tempfile.TemporaryDirectory(prefix="link-node-id-") as directory:
            binary = Path(directory) / "harness"
            r = subprocess.run(
                [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-variable", *defines,
                 "-I", str(ROOT / "tests/identity_fakes"), "-I", str(ROOT / "tests/link_fakes"),
                 "-I", str(ROOT / "main"),
                 str(ROOT / "tests/link_node_id_harness.c"), str(ROOT / "main/identity.c"),
                 str(ROOT / "main/config_store.c"), "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            r = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            return r.stdout

    def test_gadget_build(self) -> None:
        # New setup -> gadget-abcdef, stored, kept through reboots and token
        # updates; a stored homelink- id kept until the next setup commits
        # (an abandoned or power-cut one keeps it, and the handover names it
        # until then); a reset, an unpair or cleared credentials -> gadget-;
        # credentials without a stored id never go by homelink-.
        self.assertIn("node id harness (gadget): PASS", self.run_harness(True))

    def test_wifi_build(self) -> None:
        # The Wi-Fi builds (no BLE audio) the same way.
        self.assertIn("node id harness (Wi-Fi): PASS", self.run_harness(False))

    def test_home_link_build(self) -> None:
        # MUSE_NODE_ID_PREFIX "homelink": homelink-abcdef offered and stored,
        # credentials without a stored id kept under it, a stored gadget- id
        # kept until the next setup.
        self.assertIn("node id harness (Home Link): PASS", self.run_harness(False, home_link=True))

    def test_home_link_gadget_build(self) -> None:
        self.assertIn("node id harness (Home Link): PASS", self.run_harness(True, home_link=True))


class NodeIdSourceTest(unittest.TestCase):
    """Where the app takes the setup id and where the id in use."""

    app = (ROOT / "main/app.c").read_text()


    def test_runtime_uses_the_id_in_use(self) -> None:
        for body in ("static bool migrate_legacy_auth_token_locked(",
                     "static bool ensure_access_token_ready_with_gate_held("):
            self.assertIn("identity_node_id()", _function_body(self.app, body))
            self.assertNotIn("identity_setup_node_id()", _function_body(self.app, body))
        self.assertIn("noise_ctrl_init(identity_node_id(), identity_ble_name(), on_ws_control_status)", self.app)


    def test_handover_names_the_current_pairs_id(self) -> None:
        # The device session's credentials: the id stored with the current
        # pair (journal-aware, as the pair is), else the id in use; never the
        # setup id a re-setup offers before its commit.
        glue = (ROOT / "main/mg_glue.c").read_text()
        creds = _function_body(glue, "static bool session_credentials(mg_session_creds_t *c)")
        self.assertIn("app_gadget_read_session_setup(c->node_id, sizeof(c->node_id)", creds)
        app = (ROOT / "main/app.c").read_text()
        snapshot = _function_body(app, "bool app_gadget_read_session_setup(")
        self.assertIn("config_get_node_id(node_id, node_size)", snapshot)
        self.assertIn('snprintf(c->node_id, sizeof(c->node_id), "%s", identity_node_id());', creds)
        # ...but credentials stored without an id only where they're this build's.
        fallback = creds[creds.index("if (!c->node_id[0]) {"):creds.index("snprintf(c->node_id")]
        self.assertIn("if (!identity_unstored_id_usable()) {", fallback)
        self.assertIn("return false;", fallback)
        self.assertNotIn("identity_setup_node_id", creds)
        store = (ROOT / "main/config_store.c").read_text()
        self.assertIn('config_get_str(config_reprovision_open() ? "rp_node" : "node_id", out, size)',
                      _function_body(store, "bool config_get_node_id(char *out, size_t size)"))

    def test_no_build_switch(self) -> None:
        # One id per build: no Kconfig option chooses it, and no overlay
        # sets the removed one.
        kconfig = (ROOT / "main/Kconfig.projbuild").read_text()
        self.assertNotIn("NODE_ID_PREFIX", kconfig)
        for overlay in sorted((ROOT / "devices").glob("sdkconfig.*")):
            self.assertNotIn("NODE_ID_PREFIX", overlay.read_text(), overlay.name)
        identity = (ROOT / "main/identity.c").read_text()
        self.assertIn('#ifndef MUSE_NODE_ID_PREFIX\n#define MUSE_NODE_ID_PREFIX "gadget"\n#endif', identity)

    def test_boot_clears_credentials_without_their_id(self) -> None:
        # Both boot paths: a set-up device whose node id is absent (not
        # unreadable) is unpaired unless its credentials are usable here. An
        # unpair's owner cleanup comes first (a power cut before the erase
        # redoes it), before the proof key repair (a setup from before ids
        # has no key either), and an update still to be verified is kept
        # rather than rolled back to an image whose pairing is gone.
        app = self.app
        start = app.index('ESP_LOGW(TAG, "set up with no node id at boot; unpairing for a fresh setup");')
        check = app[app.rindex("    if (", 0, start):start]
        for part in ("setup_complete", "provisioned", "!identity_unstored_id_usable()",
                     'config_key_lookup("node_id") == CONFIG_KEY_NOT_FOUND'):
            self.assertIn(part, check)
        block = app[start:app.index("setup_complete = false;", start)]
        self.assertIn("if (s_ota_pending_verify && esp_ota_mark_app_valid_cancel_rollback() == ESP_OK)", block)
        self.assertLess(block.index('forget_owner_at_boot("set up with no node id");'),
                        block.index("(config_wifi_skipped() ? config_clear_setup() : config_unpair())"))
        self.assertLess(start, app.index('ESP_LOGW(TAG, "set up with no proof key at boot; clearing for a fresh setup");'))
        standalone = _function_body(app, "static void __attribute__((noreturn)) run_ble_standalone(void)")
        self.assertIn('bool no_id = !identity_unstored_id_usable() && config_key_lookup("node_id") == CONFIG_KEY_NOT_FOUND;',
                      standalone)
        self.assertIn("? !have_key || no_id", standalone)
        self.assertLess(standalone.index('if (setup_complete && no_id) forget_owner_at_boot("set up with no node id");'),
                        standalone.index("if (!config_clear_setup()) {"))
        # The owner cleanup is an unpair's (reset_setup_with_gate_held).
        forget = _function_body(app, "static void forget_owner_at_boot(const char *why)")
        for part in ("passcode_forget(why)", "forget_owner_links()", "muse_apps_forget_all();", "muse_avatar_clear();"):
            self.assertIn(part, forget)

    def test_the_id_goes_with_the_tokens(self) -> None:
        store = (ROOT / "main/config_store.c").read_text()
        for clear in ("bool config_clear_pairing(void)", "bool config_clear_setup(void)"):
            self.assertIn('"node_id"', _function_body(store, clear))


if __name__ == "__main__":
    unittest.main()
