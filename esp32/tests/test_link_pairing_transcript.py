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

import base64
import hashlib
import hmac
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FIXTURES = json.loads((ROOT / "tests/vectors/link_pairing_v6.json").read_text())
VECTORS = FIXTURES["vectors"]
SUITE = "p384-mlkem1024-hkdf-sha384-aes-gcm-v1"


def _cc_command() -> list[str]:
    cmd = shlex.split(os.environ.get("CC", "cc"))
    # Fail rather than skip: a missing compiler must not let the pairing
    # security checks pass silently.
    if not cmd or shutil.which(cmd[0]) is None:
        raise RuntimeError("C compiler not available; set CC")
    return cmd


def decode(value: str) -> bytes:
    return base64.urlsafe_b64decode(value + "=" * (-len(value) % 4))


class LinkPairingTranscriptTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.tmp = tempfile.TemporaryDirectory()
        cls.binary = Path(cls.tmp.name) / "transcript"
        subprocess.run([
            *_cc_command(), "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "main"),
            str(ROOT / "main/pairing_transcript.c"),
            str(ROOT / "tests/link_pairing_transcript_harness.c"),
            "-o", str(cls.binary),
        ], check=True)

    @classmethod
    def tearDownClass(cls) -> None:
        cls.tmp.cleanup()

    def test_firmware_v6_transcripts_match_shared_mobile_vectors(self) -> None:
        self.assertEqual({v["name"] for v in VECTORS}, {
            "official_v6", "community_v6", "community_app_v6",
        })
        for vector in VECTORS:
            with self.subTest(vector=vector["name"]):
                self.assertEqual(vector["version"], 6)
                self.assertEqual(vector["selected_cipher_suite"], SUITE)
                transcript = subprocess.check_output([
                    str(self.binary), str(int(vector["community"])), str(vector["pairing_auth_epoch"]),
                    vector["pairing_policy"],
                    *[vector[key] for key in (
                        "device_id", "node_id", "mac", "firmware_version", "mobile_pub",
                        "device_pub", "mobile_kem_pub", "kem_ciphertext",
                        "mobile_nonce", "device_nonce",
                    )],
                ])
                self.assertEqual(transcript, vector["transcript"].encode())
                self.assertFalse(transcript.endswith(b"\n"))
                self.assertIn(f"selected_cipher_suite={SUITE}\n".encode(), transcript)
                self.assertEqual(hashlib.sha384(transcript).digest(), decode(vector["transcript_hash"]))
                # The wire sizes of pairing v6.
                for key, size in (("mobile_pub", 97), ("device_pub", 97),
                                  ("mobile_kem_pub", 1568), ("kem_ciphertext", 1568),
                                  ("mobile_nonce", 16), ("device_nonce", 16),
                                  ("transcript_hash", 48), ("session_id", 16)):
                    self.assertEqual(len(decode(vector[key])), size, key)
        self.assertEqual(len({v["transcript_hash"] for v in VECTORS}), len(VECTORS))
        self.assertEqual(len({v["session_id"] for v in VECTORS}), len(VECTORS))

    def test_shared_keys_proof_and_records(self) -> None:
        try:
            from cryptography.exceptions import InvalidTag
            from cryptography.hazmat.primitives import hashes
            from cryptography.hazmat.primitives.asymmetric import ec, utils
            from cryptography.hazmat.primitives.ciphers.aead import AESGCM
        except ModuleNotFoundError as exc:
            raise unittest.SkipTest("cryptography required for real ECDH/ECDSA/AES-GCM vectors") from exc

        def expand(key: bytes, info: bytes, length: int) -> bytes:
            # HKDF-SHA384 expand, one block: every output is at most 48 bytes.
            return hmac.new(key, info + b"\x01", hashlib.sha384).digest()[:length]

        for v in VECTORS:
            with self.subTest(vector=v["name"]):
                mobile = ec.derive_private_key(int(v["mobile_private_scalar_hex"], 16), ec.SECP384R1())
                device = ec.derive_private_key(int(v["device_private_scalar_hex"], 16), ec.SECP384R1())
                device_pub = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP384R1(), decode(v["device_pub"]))
                mobile_pub = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP384R1(), decode(v["mobile_pub"]))
                shared = mobile.exchange(ec.ECDH(), device_pub)
                self.assertEqual(shared, device.exchange(ec.ECDH(), mobile_pub))
                self.assertEqual(len(shared), 48)
                self.assertEqual(shared.hex(), v["ecdh_secret_hex"])
                # test_mlkem1024_encaps.py checks the ML-KEM secret itself.
                kem_secret = bytes.fromhex(v["kem_secret_hex"])
                self.assertEqual(len(kem_secret), 32)
                transcript = v["transcript"].encode()
                digest = hashlib.sha384(transcript).digest()
                salt = hashlib.sha384(decode(v["mobile_nonce"]) + decode(v["device_nonce"]) + digest).digest()
                prk = hmac.new(salt, shared + kem_secret, hashlib.sha384).digest()
                secret = expand(prk, b"hatch-link ble setup v1", 48)
                self.assertEqual(secret.hex(), v["session_secret_hex"])
                tx = expand(secret, b"mobile->device", 32)
                rx = expand(secret, b"device->mobile", 32)
                self.assertEqual(tx.hex(), v["mobile_tx_key_hex"])
                self.assertEqual(rx.hex(), v["mobile_rx_key_hex"])
                self.assertEqual(expand(secret, b"session id", 16), decode(v["session_id"]))
                if v["community"]:
                    self.assertNotIn("device_proof", v)
                else:
                    # Unchanged from v5: ECDSA-P256 over SHA-256 of the transcript.
                    proof = decode(v["device_proof"])
                    self.assertEqual(len(proof), 64)
                    signature = utils.encode_dss_signature(int.from_bytes(proof[:32], "big"), int.from_bytes(proof[32:], "big"))
                    key = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), decode(v["auth_public_key"]))
                    key.verify(signature, hashlib.sha256(transcript).digest(),
                               ec.ECDSA(utils.Prehashed(hashes.SHA256())))
                for name, record_key, other_key, direction in (
                    ("client_finished", tx, rx, 0), ("device_status", rx, tx, 1),
                ):
                    encrypted = decode(v[f"{name}_ciphertext"]) + decode(v[f"{name}_tag"])
                    nonce = bytes([direction]) + bytes(11)
                    aad = f'hatch-link ble setup v1|{v["session_id"]}|{"m2d" if direction == 0 else "d2m"}|0'.encode()
                    self.assertEqual(aad.decode(), v[f"{name}_aad"])
                    self.assertEqual(AESGCM(record_key).decrypt(nonce, encrypted, aad).decode(),
                                     v[f"{name}_plaintext"])
                    for bad_nonce, bad_aad, bad_key in (
                        (bytes([direction ^ 1]) + bytes(11), aad, record_key),
                        (nonce, aad + b"x", record_key),
                        (nonce, aad, other_key),
                    ):
                        with self.assertRaises(InvalidTag):
                            AESGCM(bad_key).decrypt(bad_nonce, encrypted, bad_aad)

    def test_generator_reproduces_the_fixtures(self) -> None:
        try:
            import cryptography  # noqa: F401
        except ModuleNotFoundError as exc:
            raise unittest.SkipTest("cryptography required to regenerate the fixtures") from exc
        try:
            version = subprocess.run(["openssl", "version"], capture_output=True, text=True).stdout
        except FileNotFoundError:
            version = ""
        match = re.match(r"OpenSSL (\d+)\.(\d+)", version)
        if not match or (int(match[1]), int(match[2])) < (3, 5):
            raise unittest.SkipTest("an OpenSSL 3.5+ command line (ML-KEM) is required")
        generated = subprocess.run(
            [sys.executable, str(ROOT / "tests/gen_link_pairing_v6.py")],
            capture_output=True, text=True)
        self.assertEqual(generated.returncode, 0, generated.stderr)
        self.assertEqual(generated.stdout,
                         (ROOT / "tests/vectors/link_pairing_v6.json").read_text())

    def test_invalid_kem_key_differs_only_in_its_first_coefficient(self) -> None:
        # FIPS 203 section 7.2: the first 12-bit coefficient is 4095, above 3328.
        valid = decode(VECTORS[0]["mobile_kem_pub"])
        invalid = decode(FIXTURES["invalid"]["mobile_kem_pub_coefficient_out_of_range"])
        self.assertEqual(len(invalid), 1568)
        self.assertEqual(invalid[2:], valid[2:])
        self.assertEqual(invalid[0] | ((invalid[1] & 0x0F) << 8), 4095)
        self.assertLess(valid[0] | ((valid[1] & 0x0F) << 8), 3329)


if __name__ == "__main__":
    unittest.main()
