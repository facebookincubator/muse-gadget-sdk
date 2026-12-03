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

"""Exercise the actual firmware handshake with real host crypto.

Run after ESP-IDF and managed components are installed:
  IDF_PATH=/path/to/esp-idf python3 -m unittest tests.test_link_pairing_handshake
Optional overrides: MBEDTLS_SOURCE_DIR (Mbed TLS project root containing
 tf-psa-crypto/) and CJSON_SOURCE_DIR (directory containing cJSON.c and cJSON.h).
The eFuse hardware handle maps to a throwaway test scalar; no physical device or
production key is accessed. This does not validate ESP32 hardware signing.
"""
from __future__ import annotations

import hashlib
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest

# Also run as tests.test_link_pairing_handshake (see above).
sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_cjson import cjson_dir, cjson_source, require_cjson  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]


class LinkPairingHandshakeTest(unittest.TestCase):
    _temp: tempfile.TemporaryDirectory | None = None
    _harnesses: dict[tuple[bool, bool], Path] = {}

    @classmethod
    def tearDownClass(cls) -> None:
        if cls._temp:
            cls._temp.cleanup()

    def run_checked(self, command: list[str], cwd: Path) -> str:
        result = subprocess.run(command, cwd=cwd, text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stdout[-12000:] + result.stderr[-12000:])
        return result.stdout

    def harnesses(self) -> dict[tuple[bool, bool], Path]:
        """The harness for each (manufacturer_attestation, gadget) build, built once per run."""
        cls = type(self)
        if cls._harnesses:
            return cls._harnesses
        idf_path = os.environ.get("IDF_PATH")
        crypto_path = os.environ.get("MBEDTLS_SOURCE_DIR")
        if crypto_path:
            mbedtls = Path(crypto_path).resolve()
        elif idf_path:
            mbedtls = Path(idf_path).resolve() / "components/mbedtls/mbedtls"
        else:
            self.skipTest("Set IDF_PATH or MBEDTLS_SOURCE_DIR for real-crypto pairing tests")
        crypto = mbedtls / "tf-psa-crypto"
        self.assertTrue(
            (crypto / "CMakeLists.txt").is_file(),
            "The selected ESP-IDF/Mbed TLS source has no tf-psa-crypto project",
        )
        cjson = require_cjson(cjson_dir()).resolve()
        cc = shlex.split(os.environ.get("CC", "cc"))
        cmake = shutil.which("cmake")
        self.assertTrue(cmake and cc and shutil.which(cc[0]), "Host C compiler and CMake are required")
        run = self.run_checked

        if cls._temp:   # an earlier build that failed
            cls._temp.cleanup()
        cls._temp = tempfile.TemporaryDirectory(prefix="link-pairing-test-")
        temp = Path(cls._temp.name).resolve()
        compat = temp / "compat"
        (compat / "mbedtls").mkdir(parents=True)
        # IDF relocated these public wrappers while retaining upstream APIs.
        # Map directly to the software headers; do not enable ESP hardware.
        for name in ("bignum", "ecp"):
            (compat / "mbedtls" / f"{name}.h").write_text(
                '#pragma once\n#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS\n'
                f'#include "mbedtls/private/{name}.h"\n'
            )
        (compat / "sdkconfig.h").write_text("")
        build = temp / "crypto-build"
        run([
            cmake, "-S", str(mbedtls), "-B", str(build),
            "-DENABLE_TESTING=OFF", "-DENABLE_PROGRAMS=OFF", "-DGEN_FILES=OFF",
            "-DMBEDTLS_FATAL_WARNINGS=OFF", "-DDISABLE_PACKAGE_CONFIG_AND_INSTALL=ON",
            "-DCMAKE_BUILD_TYPE=Release", f"-DCMAKE_C_COMPILER={cc[0]}",
            "-DCMAKE_C_FLAGS=-I" + shlex.quote(str(compat)),
        ], temp)
        run([cmake, "--build", str(build), "--target", "tfpsacrypto", "-j", "4"], temp)
        built_crypto = build / "tf-psa-crypto"
        includes = [
            ROOT / "tests/pairing_fakes", ROOT / "tests/secure_random_fakes",
            ROOT / "components/secure_random/include", compat, ROOT / "main", cjson,
            crypto / "include", crypto / "drivers/builtin/include", crypto / "core",
            crypto / "drivers/builtin/src", built_crypto / "core",
        ]
        # Every archive the tfpsacrypto target built: the set and the names
        # differ between TF-PSA-Crypto releases (ESP-IDF v6.0.1 has 1.0,
        # v6.0.3 has 1.1).
        core = built_crypto / "core/libtfpsacrypto.a"
        libraries = [core, *sorted(set(built_crypto.rglob("*.a")) - {core})]
        # A Muse Gadget build too (CONFIG_MUSE_GADGET_BLE_AUDIO): its prompt has no timer and one press
        # confirms it, whenever it began.
        harnesses = {}
        for enabled, gadget in ((False, False), (True, False), (False, True)):
            executable = temp / f"pairing-{int(enabled)}-{int(gadget)}"
            command = [
                *cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-function", "-Wno-unused-variable",
                f"-DTEST_PAIRING_EFUSE_AUTH={int(enabled)}",
                f"-DCONFIG_MUSE_GADGET_BLE_AUDIO={int(gadget)}",
                # secure_random.c with the BT controller's status faked
                # (the harness turns the radio off and on).
                "-DCONFIG_BT_CONTROLLER_ENABLED=1", "-DTEST_COUNT_RNG_DRAWS=1",
            ]
            for include in includes:
                command.extend(["-I", str(include)])
            library_args = [str(path) for path in libraries]
            if sys.platform.startswith("linux"):
                library_args = ["-Wl,--start-group", *library_args, "-Wl,--end-group"]
            command.extend([
                str(ROOT / "tests/link_pairing_handshake_harness.c"),
                str(ROOT / "main/pairing_transcript.c"),
                str(ROOT / "main/pairing_signer_policy.c"), str(ROOT / "main/token_fp.c"),
                str(ROOT / "components/secure_random/secure_random.c"),
                *cjson_source(cjson),
                *library_args, "-o", str(executable),
            ])
            run(command, temp)
            harnesses[(enabled, gadget)] = executable
        cls._harnesses = harnesses
        return harnesses

    def test_actual_pairing_modes_and_session_transitions(self) -> None:
        for (enabled, gadget), executable in self.harnesses().items():
            with self.subTest(manufacturer_attestation=enabled, gadget=gadget):
                out = self.run_checked([str(executable)], executable.parent)
                self.assertIn("PASS actual pairing:", out)
                # Each of the hello's security draws refused without a radio (secure_random).
                self.assertRegex(out, r"no radio: hello refused at each of its \d+ security draws")
                # token_fp_text(): the length and a SHA-256 prefix (what tools/redact.py's
                # fingerprint() prints too), none of the token's characters.
                fake = "mgst_FAKEfakeFAKEfake0123456789abcdefghijklmnopq"
                want = f"48 chars, sha256 {hashlib.sha256(fake.encode()).hexdigest()[:8]}"
                self.assertIn(f"FP {want}\n", out)
                self.assertNotIn(fake[5:], out)

    def scenario(self, name: str) -> None:
        executable = self.harnesses()[(False, False)]
        self.assertIn(f"ok {name}\n", self.run_checked([str(executable), name], executable.parent))

    # A record's counter goes through link_pairing_decrypt_command() as the phone sends it. Each refused record is
    # one the gadget accepts under its own label (sealed at the counter it expects), so only the label is wrong.
    def test_record_counter_must_be_a_decimal_string(self) -> None:
        # A JSON number, an empty string, a sign, whitespace, a fraction, an exponent or hex: refused.
        self.scenario("counter-not-decimal")

    def test_record_counter_past_uint64_is_refused_not_wrapped(self) -> None:
        # 2^64 + n, 2^65 + n or 10 * 2^64 + n: refused, never read as n.
        self.scenario("counter-past-uint64")

    def test_record_counter_must_be_the_next_one(self) -> None:
        # An earlier counter, one ahead, or the largest: refused, though the record itself is the expected one.
        self.scenario("counter-not-next")

    def test_a_refused_record_takes_no_counter(self) -> None:
        # After a refused record the next counter's record is refused too, and a session whose first record was
        # refused can't count as having its finished one.
        self.scenario("refused-keeps-counter")


if __name__ == "__main__":
    unittest.main()
