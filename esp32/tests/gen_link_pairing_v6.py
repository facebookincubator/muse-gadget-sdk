#!/usr/bin/env python3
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

"""Generate the pairing v6 fixtures (link_pairing_v6.json).

Needs Python `cryptography` and an `openssl` command line of version 3.5 or
later (ML-KEM). Everything is derived from the fixed inputs below, so two runs
give the same file.

    python3 tests/gen_link_pairing_v6.py > tests/vectors/link_pairing_v6.json
"""

import base64
import hashlib
import json
import os
import subprocess
import sys
import tempfile

from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.asymmetric.utils import decode_dss_signature
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
from cryptography.hazmat.primitives.kdf.hkdf import HKDF, HKDFExpand
from cryptography.hazmat.primitives.serialization import Encoding, PublicFormat

SUITE = "p384-mlkem1024-hkdf-sha384-aes-gcm-v1"
RECORD_LABEL = b"hatch-link ble setup v1"
P384_ORDER = int(
    "ffffffffffffffffffffffffffffffffffffffffffffffffc7634d81f4372ddf"
    "581a0db248b0a77aecec196accc52973", 16)
KEM_PUB_BYTES = 1568
KEM_CT_BYTES = 1568

NOTE = (
    "Public synthetic test data only: locally administered example MAC; P-384 "
    "private scalars derived from the labels in mobile_scalar_label and "
    "device_scalar_label (SHA-384 of the label, reduced into the scalar range); "
    "the ML-KEM-1024 key pair from the 64-byte seed d||z in mobile_kem_seed_hex "
    "and the encapsulation from the 32-byte value m in device_kem_coins_hex; "
    "P-256 private scalar 3 as the test manufacturer signing key; "
    "counter-pattern nonces. No device or account data. Never provision these "
    "keys into hardware or firmware images."
)


def b64u(data: bytes) -> str:
    return base64.urlsafe_b64encode(data).rstrip(b"=").decode()


def scalar_from_label(label: str) -> int:
    return int.from_bytes(hashlib.sha384(label.encode()).digest(), "big") % (P384_ORDER - 1) + 1


def point(key: ec.EllipticCurvePrivateKey) -> bytes:
    return key.public_key().public_bytes(Encoding.X962, PublicFormat.UncompressedPoint)


def openssl(*args: str) -> None:
    subprocess.run(["openssl", *args], check=True, capture_output=True)


def mlkem_1024(seed: bytes, coins: bytes):
    """(encapsulation key, ciphertext, shared secret), all from OpenSSL."""
    with tempfile.TemporaryDirectory() as tmp:
        sk, pk, der = (os.path.join(tmp, n) for n in ("sk.pem", "pk.pem", "pk.der"))
        ct, ss, ss2 = (os.path.join(tmp, n) for n in ("ct.bin", "ss.bin", "ss2.bin"))
        openssl("genpkey", "-algorithm", "ML-KEM-1024", "-pkeyopt", "hexseed:" + seed.hex(), "-out", sk)
        openssl("pkey", "-in", sk, "-pubout", "-out", pk)
        openssl("pkey", "-in", pk, "-pubin", "-outform", "DER", "-out", der)
        openssl("pkeyutl", "-encap", "-inkey", pk, "-pubin", "-out", ct, "-secret", ss,
                "-pkeyopt", "hexikme:" + coins.hex())
        openssl("pkeyutl", "-decap", "-inkey", sk, "-in", ct, "-secret", ss2)
        ek = open(der, "rb").read()[-KEM_PUB_BYTES:]
        ciphertext, secret, decapsulated = (open(p, "rb").read() for p in (ct, ss, ss2))
    assert len(ek) == KEM_PUB_BYTES and len(ciphertext) == KEM_CT_BYTES and len(secret) == 32
    assert secret == decapsulated
    return ek, ciphertext, secret


def transcript_text(v: dict) -> str:
    return "\n".join([
        "hatch-link-pairing-v6",
        "version=6",
        "initiator_role=mobile",
        "responder_role=link",
        "device_id=" + v["device_id"],
        "node_id=" + v["node_id"],
        "mac=" + v["mac"],
        "model=" + v["model"],
        "firmware_version=" + v["firmware_version"],
        "selected_cipher_suite=" + SUITE,
        "pairing_auth=" + v["pairing_auth"],
        "pairing_auth_epoch=%d" % v["pairing_auth_epoch"],
        "pairing_policy=" + v["pairing_policy"],
        "confirm_timeout_seconds=%d" % v["confirm_timeout_seconds"],
        "mobile_pub=" + v["mobile_pub"],
        "device_pub=" + v["device_pub"],
        "mobile_kem_pub=" + v["mobile_kem_pub"],
        "kem_ciphertext=" + v["kem_ciphertext"],
        "mobile_nonce=" + v["mobile_nonce"],
        "device_nonce=" + v["device_nonce"],
    ])


def expand(prk: bytes, info: bytes, length: int) -> bytes:
    return HKDFExpand(hashes.SHA384(), length, info).derive(prk)


def record(key: bytes, direction: int, counter: int, session_id: str, plaintext: str):
    nonce = bytes([direction, 0, 0, 0]) + counter.to_bytes(8, "big")
    aad = "%s|%s|%s|%d" % (RECORD_LABEL.decode(), session_id, "m2d" if direction == 0 else "d2m", counter)
    sealed = AESGCM(key).encrypt(nonce, plaintext.encode(), aad.encode())
    return aad, b64u(sealed[:-16]), b64u(sealed[-16:])


def vector(name: str, *, auth: str, epoch: int, policy: str, timeout: int) -> dict:
    mobile_label = "pairing v6 test vector: mobile P-384 scalar"
    device_label = "pairing v6 test vector: device P-384 scalar"
    mobile_scalar = scalar_from_label(mobile_label)
    device_scalar = scalar_from_label(device_label)
    mobile_key = ec.derive_private_key(mobile_scalar, ec.SECP384R1())
    device_key = ec.derive_private_key(device_scalar, ec.SECP384R1())
    seed = bytes(range(0x20, 0x60))
    coins = bytes(range(0x60, 0x80))
    kem_pub, kem_ct, kem_secret = mlkem_1024(seed, coins)

    v = {
        "name": name,
        "community": auth == "none",
        "version": 6,
        "pairing_auth": auth,
        "pairing_auth_epoch": epoch,
        "device_id": "hatch-link:02:00:00:00:00:01",
        "node_id": "homelink-000001",
        "mac": "02:00:00:00:00:01",
        "model": "hatch_link",
        "firmware_version": "1.0.0",
        "selected_cipher_suite": SUITE,
        "pairing_policy": policy,
        "confirm_timeout_seconds": timeout,
        "mobile_scalar_label": mobile_label,
        "device_scalar_label": device_label,
        "mobile_private_scalar_hex": "%096x" % mobile_scalar,
        "device_private_scalar_hex": "%096x" % device_scalar,
        "mobile_pub": b64u(point(mobile_key)),
        "device_pub": b64u(point(device_key)),
        "mobile_kem_seed_hex": seed.hex(),
        "mobile_kem_pub": b64u(kem_pub),
        "device_kem_coins_hex": coins.hex(),
        "kem_ciphertext": b64u(kem_ct),
        "mobile_nonce": b64u(bytes(range(0x00, 0x10))),
        "device_nonce": b64u(bytes(range(0x10, 0x20))),
    }

    ecdh_secret = mobile_key.exchange(ec.ECDH(), device_key.public_key())
    assert ecdh_secret == device_key.exchange(ec.ECDH(), mobile_key.public_key())
    assert len(ecdh_secret) == 48
    transcript = transcript_text(v)
    transcript_hash = hashlib.sha384(transcript.encode()).digest()
    ikm = ecdh_secret + kem_secret
    salt = hashlib.sha384(bytes(range(0x00, 0x10)) + bytes(range(0x10, 0x20)) + transcript_hash).digest()
    session_secret = HKDF(hashes.SHA384(), 48, salt, RECORD_LABEL).derive(ikm)
    mobile_tx_key = expand(session_secret, b"mobile->device", 32)
    mobile_rx_key = expand(session_secret, b"device->mobile", 32)
    session_id = b64u(expand(session_secret, b"session id", 16))

    v.update({
        "ecdh_secret_hex": ecdh_secret.hex(),
        "kem_secret_hex": kem_secret.hex(),
        "transcript": transcript,
        "transcript_hash": b64u(transcript_hash),
        "session_secret_hex": session_secret.hex(),
        "mobile_tx_key_hex": mobile_tx_key.hex(),
        "mobile_rx_key_hex": mobile_rx_key.hex(),
        "session_id": session_id,
    })

    finished = '{"action":"pairing_client_finished"}'
    aad, ciphertext, tag = record(mobile_tx_key, 0, 0, session_id, finished)
    v.update({
        "client_finished_plaintext": finished,
        "client_finished_aad": aad,
        "client_finished_ciphertext": ciphertext,
        "client_finished_tag": tag,
    })
    status = '{"type":"status","status":"%s"}' % (
        "confirm_required" if policy == "confirm_press" else "pairing_confirmed")
    aad, ciphertext, tag = record(mobile_rx_key, 1, 0, session_id, status)
    v.update({
        "device_status_plaintext": status,
        "device_status_aad": aad,
        "device_status_ciphertext": ciphertext,
        "device_status_tag": tag,
    })

    if auth != "none":
        signer = ec.derive_private_key(3, ec.SECP256R1())
        der = signer.sign(transcript.encode(), ec.ECDSA(hashes.SHA256(), deterministic_signing=True))
        r, s = decode_dss_signature(der)
        v["auth_public_key"] = b64u(point(signer))
        v["device_proof"] = b64u(r.to_bytes(32, "big") + s.to_bytes(32, "big"))
    return v


def main() -> None:
    vectors = [
        vector("community_v6", auth="none", epoch=0, policy="confirm_press", timeout=60),
        vector("official_v6", auth="fleet_ecdsa_p256_v1", epoch=1, policy="confirm_press", timeout=60),
        vector("community_app_v6", auth="none", epoch=0, policy="confirm_app", timeout=0),
    ]
    # An encapsulation key whose first coefficient is 4095, outside 0..3328:
    # FIPS 203 section 7.2 has the device refuse it.
    bad = bytearray(base64.urlsafe_b64decode(vectors[0]["mobile_kem_pub"] + "=="))
    bad[0] = 0xFF
    bad[1] |= 0x0F
    out = {
        "note": NOTE,
        "vectors": vectors,
        "invalid": {
            "mobile_kem_pub_coefficient_out_of_range": b64u(bytes(bad)),
        },
    }
    json.dump(out, sys.stdout, indent=2)
    sys.stdout.write("\n")


if __name__ == "__main__":
    main()
