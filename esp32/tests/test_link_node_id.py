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

A gadget's new setup offers node_id gadget-XXXXXX (the same six hex digits as
before) with CONFIG_MUSE_GADGET_NODE_ID_PREFIX, else homelink-XXXXXX, and
stores it with its tokens (and K). A device set up earlier keeps its stored
id, or the homelink-XXXXXX a setup that stored none was issued tokens for,
until a setup commits a new one. A plain Home Link keeps homelink-XXXXXX.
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
    def run_harness(self, gadget: bool, gadget_ids: bool = False) -> str:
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
        if gadget_ids:
            defines += ["-DGADGET_IDS", "-DCONFIG_MUSE_GADGET_NODE_ID_PREFIX=1"]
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
        # New setup -> gadget-abcdef; a stored homelink- id survives reboots,
        # an update's boot and a credentials update; a stored id is never
        # renamed; a re-setup takes gadget-, an abandoned or power-cut one
        # keeps homelink-; a reset, or an unpair, then a new setup ->
        # gadget-; credentials without a stored id stay homelink-.
        self.assertIn("node id harness (gadget): PASS", self.run_harness(True, gadget_ids=True))

    def test_gadget_release_build(self) -> None:
        # CONFIG_MUSE_GADGET_NODE_ID_PREFIX off (off by default; bench builds
        # turn it on): homelink- for new setups, the id
        # still stored at the commit, a stored gadget- id kept until the next
        # setup, the handover naming the current pair's id.
        self.assertIn("node id harness (gadget, release): PASS", self.run_harness(True))

    def test_plain_home_link_build(self) -> None:
        # Homelink- offered and stored; a stored gadget- id kept until the
        # next setup; credentials without a stored id are homelink-.
        self.assertIn("node id harness (Home Link): PASS", self.run_harness(False))

    def test_plain_home_link_ignores_the_switch(self) -> None:
        # A plain Home Link offers homelink- with
        # CONFIG_MUSE_GADGET_NODE_ID_PREFIX on too.
        self.assertIn("node id harness (Home Link, gadget ids on): PASS", self.run_harness(False, gadget_ids=True))


if __name__ == "__main__":
    unittest.main()
