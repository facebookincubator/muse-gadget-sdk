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

"""Gadget routes on the real session/codec."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from test_link_ota import function_source

ROOT = Path(__file__).resolve().parents[1]


class GadgetTransportTest(unittest.TestCase):
    def test_routes_frames_and_identity(self):
        source = (ROOT / "main/noise_control.cpp").read_text()
        constants = source[source.index("static constexpr ServiceType GADGET_SERVICE"):
                           source.index("enum class json_send_status")]
        start = source.index("struct tunnel_emit_ctx {")
        tunnel = source[start:source.index("// ---- Extra daemon requests", start)]
        start = source.index("struct identity_fetch {")
        end = source.index("// ----", start)
        identity = source[start:end]
        start = source.index("    // 4. Open POST")
        open_control = source[start:source.index("    // Drain any stale results", start)]
        harness = (ROOT / "tests/gadget_transport_harness.cpp").read_text()
        harness = harness.replace("@CONSTANTS@", constants)
        harness = harness.replace("@FLUSH@", function_source(source, "static bool flush_outbound("))
        harness = harness.replace("@TUNNEL@", tunnel).replace("@IDENTITY@", identity)
        harness = harness.replace("@OPEN_CONTROL@", open_control)
        core = ROOT / "components/noise_core"
        with tempfile.TemporaryDirectory() as name:
            tmp = Path(name)
            (tmp / "harness.cpp").write_text(harness)
            flags = ["-Wall", "-Wextra", "-Werror", "-g", "-I", str(ROOT / "tests"),
                     "-I", str(ROOT / "tests/link_fakes"), "-I", str(core / "include")]
            sanitizer = os.environ.get("HOST_SANITIZERS", "address,undefined")
            if sanitizer:
                flags += [f"-fsanitize={sanitizer}", "-fno-omit-frame-pointer"]
            compiled = subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=c11", *flags,
                                       "-c", str(ROOT / "tests/link_fakes/cJSON.c"), "-o", str(tmp / "json.o")],
                                      capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            sources = [core / "src" / (n + ".cpp") for n in (
                "ClientSession", "InitiatorHandshake", "ServiceCodec", "Status", "Transport", "TransportFrameCodec")]
            binary = tmp / "routes"
            compiled = subprocess.run([*shlex.split(os.environ.get("CXX", "c++")), "-std=c++17", *flags,
                                       str(tmp / "harness.cpp"), str(tmp / "json.o"), *map(str, sources),
                                       "-o", str(binary)], capture_output=True, text=True)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            ran = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)


if __name__ == "__main__":
    unittest.main()
