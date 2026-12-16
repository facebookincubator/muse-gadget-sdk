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
import re
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags  # noqa: E402
from test_link_unpair_storage_contract import _function_body  # noqa: E402


ROOT = Path(__file__).resolve().parents[1]
BUILD_TOKEN = "mgst_" + "A" * 43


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
                 str(ROOT / "main/config_store.c"), str(ROOT / "main/device_key.c"),
                 str(ROOT / "tests/link_fakes/cJSON.c"),
                 "-o", str(binary)],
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


HANDOVER = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "mg_session.h"
#include "mg_token_proof.h"
@BINDING@
void mg_token_proof_wipe(void *p, size_t n) { volatile unsigned char *q = p; while (n--) *q++ = 0; }
/* What setup stored (app.c app_gadget_read_session_setup()): the pair, K and a device key, and the node id or none. */
static const char *s_stored_node;
static bool s_unreadable;   /* set up, but the setup can't be read whole now */
static bool config_set_up_or_unreadable(void) { return true; }
static bool app_gadget_read_session_setup(char *node_id, size_t node_size, char *access_token, size_t access_size,
                                          char *refresh_token, size_t refresh_size, uint64_t *access_expires_at,
                                          char *proof_k_hex, size_t proof_k_size, app_session_binding_t *binding) {
    if (s_unreadable) return false;
    snprintf(node_id, node_size, "%s", s_stored_node);
    snprintf(access_token, access_size, "access");
    snprintf(refresh_token, refresh_size, "refresh");
    *access_expires_at = 7;
    memset(proof_k_hex, 0, proof_k_size);
    memset(proof_k_hex, 'a', 64);
    memset(binding, 0, sizeof(*binding));
    snprintf(binding->device_key, sizeof(binding->device_key), "a2V5");
    return true;
}
/* identity.c: a community build, or the Home Link product's (MUSE_NODE_ID_PREFIX "homelink"). */
static bool s_home_link;
static bool identity_unstored_id_usable(void) { return s_home_link; }
static const char *identity_node_id(void) { return s_home_link ? "homelink-0a1b2c" : "gadget-0a1b2c"; }
@FUNCTIONS@
static bool all_zero(const void *p, size_t n) {
    const unsigned char *b = p;
    while (n--) if (*b++) return false;
    return true;
}
int main(void) {
    static mg_session_creds_t c;
    /* Stored with its id: handed over under it. */
    s_stored_node = "homelink-0a1b2c";
    assert(session_credentials(&c) && !strcmp(c.node_id, "homelink-0a1b2c") && !strcmp(c.access_token, "access")
           && c.proof_k_set && !strcmp(c.device_key, "a2V5"));
    /* Stored without one, on a community build: issued for homelink-, so nothing goes to the phone, and nothing
     * read is left behind. */
    memset(&c, 0, sizeof(c));
    s_stored_node = "";
    assert(!session_credentials(&c));
    assert(all_zero(c.access_token, sizeof(c.access_token)) && all_zero(c.refresh_token, sizeof(c.refresh_token))
           && all_zero(c.device_key, sizeof(c.device_key)) && all_zero(c.proof_k, sizeof(c.proof_k)) && !c.proof_k_set);
    /* The Home Link product's build: they are its id's. */
    s_home_link = true;
    assert(session_credentials(&c) && !strcmp(c.node_id, "homelink-0a1b2c") && !strcmp(c.refresh_token, "refresh"));
    /* Set up, but not readable whole now: none handed over, and marked unreadable (nothing to check an update
     * against, mg_session.c update_fits()). */
    memset(&c, 0, sizeof(c));
    s_unreadable = true;
    assert(!session_credentials(&c) && c.unreadable);
    s_unreadable = false;
    puts("PASS handover");
    return 0;
}
"""


class HandoverTest(unittest.TestCase):
    """The BLE device session's credentials (mg_glue.c session_credentials()), the real function."""

    def test_credentials_without_their_id_are_never_handed_over(self) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            raise unittest.SkipTest("C compiler not available")
        glue = (ROOT / "main/mg_glue.c").read_text()
        app_h = (ROOT / "main/app.h").read_text()
        functions = ""
        for signature in ("static bool proof_key_from_hex(", "static bool session_credentials("):
            start = glue.index(signature)
            functions += glue[start:glue.index("{", start)] + "{" + _function_body(glue, signature) + "}\n"
        binding = re.search(r"^typedef struct \{[^}]*\} app_session_binding_t;$", app_h, re.MULTILINE).group(0)
        source = HANDOVER.replace("@BINDING@", binding).replace("@FUNCTIONS@", functions)
        with tempfile.TemporaryDirectory(prefix="link-handover-") as directory:
            c_file, binary = Path(directory) / "handover.c", Path(directory) / "handover"
            c_file.write_text(source)
            r = subprocess.run(
                [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function", *sanitizer_flags(), "-g",
                 "-I", str(ROOT / "components/muse_gadget_ble/include"), "-I", str(ROOT.parent / "protocols"),
                 str(c_file), "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            r = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("PASS handover", r.stdout)


if __name__ == "__main__":
    unittest.main()
