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


if __name__ == "__main__":
    unittest.main()
