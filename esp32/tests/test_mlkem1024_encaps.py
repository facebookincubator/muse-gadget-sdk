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

"""Known answers for the vendored ML-KEM-1024 encapsulation (pairing v6).

components/mlkem_native is mlkem-native built for encapsulation only. The
harness compiles it as the firmware does and checks it against the shared
pairing fixtures, whose ML-KEM values come from OpenSSL.
"""
from __future__ import annotations

import base64
import hashlib
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import host_crypto  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
COMPONENT = ROOT / "components/mlkem_native"
FIXTURES = json.loads((ROOT / "tests/vectors/link_pairing_v6.json").read_text())
# upstream/ as vendored from mlkem-native v2.1.0: SHA-256 over each file's
# path and SHA-256, in path order. Update it with UPSTREAM.md.
UPSTREAM_DIGEST = "e176c979c849e95441a01144a66eed3e290c9ed535d932f986fa3baec1048952"


def decode(value: str) -> bytes:
    return base64.urlsafe_b64decode(value + "=" * (-len(value) % 4))


class Mlkem1024EncapsTest(unittest.TestCase):
    def test_encapsulation_matches_the_pairing_fixtures(self) -> None:
        cc = host_crypto.cc_command()
        invalid = decode(FIXTURES["invalid"]["mobile_kem_pub_coefficient_out_of_range"])
        with tempfile.TemporaryDirectory() as directory:
            tmp = Path(directory)
            binary = tmp / "mlkem1024_encaps"
            built = subprocess.run(
                [*cc, "-std=c11", "-Os", "-Wall", "-Wextra", "-Werror",
                 *host_crypto.sanitizer_flags(cc, tmp),
                 "-I", str(COMPONENT),
                 str(ROOT / "tests/mlkem1024_encaps_harness.c"), "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            for vector in FIXTURES["vectors"]:
                with self.subTest(vector=vector["name"]):
                    public_key = decode(vector["mobile_kem_pub"])
                    self.assertEqual(len(public_key), 1568)
                    ran = subprocess.run(
                        [str(binary), public_key.hex(), vector["device_kem_coins_hex"],
                         invalid.hex()],
                        capture_output=True, text=True)
                    self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
                    out = dict(line.split("=", 1) for line in ran.stdout.splitlines() if "=" in line)
                    self.assertEqual(out["ciphertext"], decode(vector["kem_ciphertext"]).hex())
                    self.assertEqual(out["secret"], vector["kem_secret_hex"])
                    # The harness also failed each allocation in turn and
                    # refused the out-of-range key.
                    self.assertTrue(ran.stdout.endswith("ok\n"), ran.stdout)
                    # The encapsulation's working memory, about 19 KB.
                    self.assertGreater(int(out["allocations"]), 0)
                    self.assertLessEqual(int(out["peak_heap_bytes"]), 20 * 1024)

    def test_upstream_subset_is_unmodified(self) -> None:
        digest = hashlib.sha256()
        upstream = COMPONENT / "upstream"
        for path in sorted(upstream.rglob("*")):
            if path.is_file() and not path.name.startswith("."):
                digest.update(path.relative_to(upstream).as_posix().encode() + b"\0")
                digest.update(hashlib.sha256(path.read_bytes()).digest())
        self.assertEqual(digest.hexdigest(), UPSTREAM_DIGEST)
        self.assertIn("v2.1.0", (COMPONENT / "UPSTREAM.md").read_text())


if __name__ == "__main__":
    unittest.main()
