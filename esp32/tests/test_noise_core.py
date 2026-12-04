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

import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import host_crypto  # noqa: E402


ROOT = Path(__file__).resolve().parents[1]
COMPONENT = ROOT / "components" / "noise_core"
EMBEDDED_CXX_FLAGS = ["-fno-exceptions", "-fno-rtti"]


# For other modules' PSA Crypto builds (test_secure_random): host_crypto.py's.
def _cxx_command() -> list[str]:
    return host_crypto.cxx_command()


def _psa_crypto_flags(cxx: list[str], tmp: Path) -> list[str]:
    return host_crypto.psa_crypto_flags(cxx, tmp)
APACHE_HEADER = (ROOT / "main" / "noise_control.cpp").read_text().split("*/", 1)[0] + "*/"
BUILT_SOURCES = (
    "ClientSession", "DeviceAuthInitiator", "InitiatorHandshake", "PrivateAuth",
    "PsaCryptoBackend", "ServiceCodec", "Status", "Transport", "TransportFrameCodec",
)


class NoiseCoreCompileTest(unittest.TestCase):
    def test_imported_core_compiles_and_links_with_psa_crypto(self) -> None:
        cxx = host_crypto.cxx_command()
        with tempfile.TemporaryDirectory() as tmpdir:
            tmp = Path(tmpdir)
            psa_crypto_flags = host_crypto.psa_crypto_flags(cxx, tmp)
            binary = tmp / "noise_core_harness"
            srcs = [COMPONENT / "src" / f"{name}.cpp" for name in BUILT_SOURCES]
            compile_cmd = [
                *cxx,
                "-std=c++17",
                "-Wall",
                "-Wextra",
                *EMBEDDED_CXX_FLAGS,
                "-g",
                "-O1",
                "-I",
                str(COMPONENT / "include"),
                str(ROOT / "tests" / "noise_core_harness.cpp"),
                *(str(src) for src in srcs),
                "-pthread",
                *psa_crypto_flags,
                "-o",
                str(binary),
            ]
            compile_proc = subprocess.run(
                compile_cmd,
                cwd=ROOT,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            self.assertEqual(
                compile_proc.returncode,
                0,
                msg=compile_proc.stdout + compile_proc.stderr,
            )

            run_proc = subprocess.run(
                [str(binary)],
                cwd=ROOT,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            self.assertEqual(
                run_proc.returncode,
                0,
                msg=run_proc.stdout + run_proc.stderr,
            )

    def test_noise_xx_vector_and_x25519_both_backends(self) -> None:
        """cacophony's Noise_XX_25519_AESGCM_SHA256 vector and RFC 7748 through
        the backend, with X25519 from PSA and from HACL* (NOISE_CORE_X25519_HACL,
        built from ESP-IDF's Everest copy, so it needs IDF_PATH)."""
        cxx = host_crypto.cxx_command()
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not shutil.which(cc[0]):
            self.skipTest("C compiler not available")
        idf_path = os.environ.get("IDF_PATH")
        if not idf_path:
            self.skipTest("Set IDF_PATH to build HACL* Curve25519 from ESP-IDF")
        everest = Path(idf_path) / "components/mbedtls/mbedtls/tf-psa-crypto/drivers/everest"
        if not (everest / "library/legacy/Hacl_Curve25519.c").exists():
            self.skipTest(f"no HACL* Curve25519 in {idf_path}")
        with tempfile.TemporaryDirectory() as tmpdir:
            tmp = Path(tmpdir)
            flags = host_crypto.psa_crypto_flags(cxx, tmp)
            for mode in ("psa", "hacl"):
                extra: list[str] = []
                if mode == "hacl":
                    obj = tmp / "x25519_hacl.o"
                    proc = subprocess.run(
                        [*cc, "-c", "-O1", "-Wall", "-Wno-unused-function",
                         "-I", str(everest / "library"),
                         "-I", str(everest / "include/tf-psa-crypto/private/everest"),
                         "-I", str(everest / "include/tf-psa-crypto/private/everest/kremlib"),
                         str(COMPONENT / "src" / "X25519Hacl.c"), "-o", str(obj)],
                        text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                    self.assertEqual(proc.returncode, 0, msg=proc.stderr)
                    extra = [str(obj), "-DNOISE_CORE_X25519_HACL=1"]
                binary = tmp / f"noise_xx_{mode}"
                proc = subprocess.run(
                    [*cxx, "-std=c++17", "-Wall", "-Wextra", "-Werror", *EMBEDDED_CXX_FLAGS, "-O1",
                     "-I", str(COMPONENT / "include"),
                     str(ROOT / "tests" / "noise_xx_vector_harness.cpp"),
                     str(COMPONENT / "src" / "PsaCryptoBackend.cpp"),
                     str(COMPONENT / "src" / "Status.cpp"),
                     str(COMPONENT / "src" / "X25519Selftest.cpp"),
                     *extra, *flags, "-o", str(binary)],
                    cwd=ROOT, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                self.assertEqual(proc.returncode, 0, msg=proc.stdout + proc.stderr)
                run = subprocess.run([str(binary)], text=True, stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE)
                with self.subTest(mode):
                    self.assertEqual(run.returncode, 0, msg=run.stdout + run.stderr)
                    self.assertIn("3 handshake + 3 transport messages and the handshake hash match", run.stdout)
                    self.assertRegex(run.stdout, r"x25519: (\d+)/\1 checks pass")
                    # The device console's self-test (`>noise.x25519`).
                    self.assertRegex(run.stdout, r"@x25519 \S+: (\d+)/\1 checks pass")
                    if mode == "hacl":
                        self.assertRegex(run.stdout, r"@x25519 .*incl\. 1,000 iterations")


class NoiseSourcesTest(unittest.TestCase):
    """Invariants of the noise_core sources."""

    def vendored_files(self) -> list[Path]:
        return sorted((COMPONENT / "include").rglob("*.h")) + sorted((COMPONENT / "src").glob("*.cpp"))

    def test_vendored_sources_carry_the_apache_header(self) -> None:
        files = self.vendored_files()
        self.assertGreater(len(files), 20)
        for path in files:
            text = path.read_text()
            with self.subTest(path=path.name):
                self.assertTrue(text.startswith(APACHE_HEADER + "\n"), path)
                self.assertNotIn("Confidential", text)
                self.assertNotIn("proprietary", text)

    def test_every_xplat_include_is_vendored(self) -> None:
        include_roots = [COMPONENT / "include"]
        for path in self.vendored_files():
            for header in re.findall(r"#include <(xplat/[^>]+)>", path.read_text()):
                with self.subTest(path=path.name, header=header):
                    self.assertTrue(any((root / header).is_file() for root in include_roots))

    def test_component_builds_list_every_vendored_source(self) -> None:
        core_cmake = (COMPONENT / "CMakeLists.txt").read_text()
        for name in BUILT_SOURCES:
            self.assertIn(f'"src/{name}.cpp"', core_cmake)
        # mbedtls 4 has no legacy API; the backend is vendored but not built.
        self.assertNotIn("MbedtlsCryptoBackend", core_cmake)
        # Attestation verifiers are products' components, not the SDK's.
        self.assertEqual([d.name for d in (ROOT / "components").iterdir()
                          if d.is_dir() and "attestation" in d.name], [])

    def test_small_buffer_and_psa_fixes_stay(self) -> None:
        # ClientSession small-buffer path: the next frame is sized to the
        # caller's buffer instead of requiring the 64 KiB maximum.
        session = (COMPONENT / "src" / "ClientSession.cpp").read_text()
        self.assertRegex(
            session,
            r"std::min\(\s*websocketPayloadScratchAndOut\.size\(\) - Transport::kTagSize,"
            r"\s*OrderedTransportFramer::kMaxEncodedFrameSize\)",
        )
        # PSA empty spans map to a valid address, never nullptr.
        psa = (COMPONENT / "src" / "PsaCryptoBackend.cpp").read_text()
        self.assertIn("return bytes.empty() ? &kEmptyData : bytes.data();", psa)
        self.assertIn("return bytes.empty() ? &emptyOutput : bytes.data();", psa)


if __name__ == "__main__":
    unittest.main()
