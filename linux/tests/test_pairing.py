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
import json
import os
from pathlib import Path

import pytest
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec, mlkem
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
from cryptography.hazmat.primitives.kdf.hkdf import HKDF, HKDFExpand

from musegadget import pairing
from musegadget.pairing import PairingError, PairingSession, PairingState

FIXTURES = json.loads(
    (Path(__file__).parent / "vectors" / "link_pairing_v6.json").read_text()
)
VECTORS = FIXTURES["vectors"]
APP = next(v for v in VECTORS if v["name"] == "community_app_v6")


def b64(data: bytes) -> str:
    return base64.urlsafe_b64encode(data).rstrip(b"=").decode()


def unb64(text: str) -> bytes:
    return base64.urlsafe_b64decode(text + "=" * (-len(text) % 4))


class FakeClock:
    def __init__(self) -> None:
        self.now = 1000.0

    def __call__(self) -> float:
        return self.now


class Mobile:
    """Mobile side of the record layer, written from the contract, not the device code."""

    def __init__(self, vector: dict) -> None:
        self.tx = AESGCM(bytes.fromhex(vector["mobile_tx_key_hex"]))
        self.rx = AESGCM(bytes.fromhex(vector["mobile_rx_key_hex"]))
        self.session_id = vector["session_id"]
        self.tx_counter = 0

    def _nonce(self, direction: int, counter: int) -> bytes:
        return bytes([direction]) + b"\0\0\0" + counter.to_bytes(8, "big")

    def _aad(self, arrow: str, counter: int) -> bytes:
        return f"hatch-link ble setup v1|{self.session_id}|{arrow}|{counter}".encode()

    def seal(self, command: dict, counter: int | None = None) -> dict:
        if counter is None:
            counter = self.tx_counter
            self.tx_counter += 1
        sealed = self.tx.encrypt(
            self._nonce(0, counter), json.dumps(command).encode(), self._aad("m2d", counter)
        )
        return {
            "action": "pairing_encrypted",
            "session_id": self.session_id,
            "counter": str(counter),
            "ciphertext": b64(sealed[:-16]),
            "tag": b64(sealed[-16:]),
        }

    def open(self, envelope: dict) -> dict:
        assert envelope["type"] == "pairing_encrypted"
        assert envelope["session_id"] == self.session_id
        counter = int(envelope["counter"])
        plain = self.rx.decrypt(
            self._nonce(1, counter),
            unb64(envelope["ciphertext"]) + unb64(envelope["tag"]),
            self._aad("d2m", counter),
        )
        return json.loads(plain)


def contract_keys(ecdh_secret: bytes, kem_secret: bytes, mobile_nonce: bytes, device_nonce: bytes,
                  transcript_hash: bytes) -> dict:
    """The record keys and the session id by the contract's key schedule, with none of pairing.py's code."""
    salt = hashlib.sha384(mobile_nonce + device_nonce + transcript_hash).digest()
    secret = HKDF(algorithm=hashes.SHA384(), length=48, salt=salt,
                  info=b"hatch-link ble setup v1").derive(ecdh_secret + kem_secret)

    def expand(info: bytes, length: int) -> bytes:
        return HKDFExpand(algorithm=hashes.SHA384(), length=length, info=info).derive(secret)

    return {
        "mobile_tx_key_hex": expand(b"mobile->device", 32).hex(),
        "mobile_rx_key_hex": expand(b"device->mobile", 32).hex(),
        "session_id": b64(expand(b"session id", 16)),
    }


def for_node_id(vector: dict, node_id: str) -> dict:
    """``vector`` with another node id in its transcript, and what follows from the transcript: its hash, the
    record keys, the session id and Mobile's first record. The fields this doesn't recompute are left out."""
    transcript = vector["transcript"].replace(f"\nnode_id={vector['node_id']}\n", f"\nnode_id={node_id}\n")
    transcript_hash = hashlib.sha384(transcript.encode()).digest()
    keys = contract_keys(bytes.fromhex(vector["ecdh_secret_hex"]), bytes.fromhex(vector["kem_secret_hex"]),
                         unb64(vector["mobile_nonce"]), unb64(vector["device_nonce"]), transcript_hash)
    sealed = AESGCM(bytes.fromhex(keys["mobile_tx_key_hex"])).encrypt(
        bytes(12), vector["client_finished_plaintext"].encode(),
        f"hatch-link ble setup v1|{keys['session_id']}|m2d|0".encode())
    stale = ("session_secret_hex", "client_finished_aad", "device_status_aad", "device_status_ciphertext",
             "device_status_tag")
    return {
        **{name: value for name, value in vector.items() if name not in stale}, **keys,
        "node_id": node_id, "transcript": transcript, "transcript_hash": b64(transcript_hash),
        "client_finished_ciphertext": b64(sealed[:-16]), "client_finished_tag": b64(sealed[-16:]),
    }


# The node id a new pairing offers (Identity.setup_node_id) is a gadget- one, and the fixtures' are homelink-:
# the app-confirmed vector as that id makes it, for the tests that run setup as the client does.
APP_GADGET = for_node_id(APP, "gadget-000001")


class FreshMobile:
    """Mobile's side of the handshake, with fresh keys and none of pairing.py's code."""

    def __init__(self) -> None:
        self.key = ec.generate_private_key(ec.SECP384R1())
        self.kem_key = mlkem.MLKEM1024PrivateKey.generate()
        self.nonce = os.urandom(16)

    def hello(self) -> dict:
        return {
            "action": "pairing_client_hello",
            "version": 6,
            "pairing_auth": "none",
            "pairing_policy": "confirm_app",
            "mobile_pub": b64(self.key.public_key().public_bytes(
                serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)),
            "mobile_kem_pub": b64(self.kem_key.public_key().public_bytes_raw()),
            "mobile_nonce": b64(self.nonce),
        }

    def finish(self, ready: dict) -> Mobile:
        """Check ``pairing_ready`` against this side's own values; returns the record layer."""
        sent = self.hello()
        device_pub, ciphertext = unb64(ready["device_pub"]), unb64(ready["kem_ciphertext"])
        assert (ready["version"], len(device_pub), device_pub[0], len(ciphertext)) == (6, 97, 4, 1568)
        transcript = "\n".join([
            "hatch-link-pairing-v6",
            "version=6",
            "initiator_role=mobile",
            "responder_role=link",
            f"device_id={ready['device_id']}",
            f"node_id={ready['node_id']}",
            f"mac={ready['mac']}",
            "model=hatch_link",
            f"firmware_version={ready['firmware_version']}",
            "selected_cipher_suite=p384-mlkem1024-hkdf-sha384-aes-gcm-v1",
            "pairing_auth=none",
            "pairing_auth_epoch=0",
            "pairing_policy=confirm_app",
            "confirm_timeout_seconds=0",
            f"mobile_pub={sent['mobile_pub']}",
            f"device_pub={ready['device_pub']}",
            f"mobile_kem_pub={sent['mobile_kem_pub']}",
            f"kem_ciphertext={ready['kem_ciphertext']}",
            f"mobile_nonce={sent['mobile_nonce']}",
            f"device_nonce={ready['device_nonce']}",
        ])
        transcript_hash = hashlib.sha384(transcript.encode()).digest()
        assert ready["transcript_hash"] == b64(transcript_hash)
        ecdh_secret = self.key.exchange(
            ec.ECDH(), ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP384R1(), device_pub))
        kem_secret = self.kem_key.decapsulate(ciphertext)
        keys = contract_keys(ecdh_secret, kem_secret, self.nonce, unb64(ready["device_nonce"]), transcript_hash)
        assert ready["session_id"] == keys["session_id"]
        return Mobile(keys)


def recorded_encapsulation(vector: dict):
    """ML-KEM-1024 with the vector's randomness, which the library can't be handed.

    For the vector's key, the vector's secret and ciphertext. Any other key
    goes to the real encapsulation, so a key the device must refuse is refused.
    """
    def encapsulate(public_key: bytes) -> tuple[bytes, bytes]:
        if public_key != unb64(vector["mobile_kem_pub"]):
            return pairing._encapsulate(public_key)
        return bytes.fromhex(vector["kem_secret_hex"]), unb64(vector["kem_ciphertext"])
    return encapsulate


def make_device(
    vector: dict = APP, clock: FakeClock | None = None, sdk_token: str | None = None,
) -> PairingSession:
    scalar = int(vector["device_private_scalar_hex"], 16)
    return PairingSession(
        node_id=vector["node_id"],
        device_id=vector["device_id"],
        mac=vector["mac"],
        firmware_version=vector["firmware_version"],
        sdk_token=sdk_token,
        clock=clock or FakeClock(),
        generate_key=lambda: ec.derive_private_key(scalar, ec.SECP384R1()),
        random_bytes=lambda n: unb64(vector["device_nonce"]),
        encapsulate=recorded_encapsulation(vector),
    )


def hello(vector: dict = APP, **overrides) -> dict:
    message = {
        "action": "pairing_client_hello",
        "version": 6,
        "pairing_auth": "none",
        "pairing_policy": "confirm_app",
        "mobile_pub": vector["mobile_pub"],
        "mobile_kem_pub": vector["mobile_kem_pub"],
        "mobile_nonce": vector["mobile_nonce"],
    }
    message.update(overrides)
    return message


def client_finished_record(vector: dict = APP) -> dict:
    return {
        "action": "pairing_encrypted",
        "session_id": vector["session_id"],
        "counter": "0",
        "ciphertext": vector["client_finished_ciphertext"],
        "tag": vector["client_finished_tag"],
    }


def confirmed_device(clock: FakeClock | None = None) -> tuple[PairingSession, Mobile, int]:
    device = make_device(clock=clock)
    device.handle_hello(hello())
    command = json.loads(device.decrypt(client_finished_record()))
    generation = device.handle_client_finished(command)
    mobile = Mobile(APP)
    mobile.tx_counter = 1
    return device, mobile, generation


# --- Vector conformance --------------------------------------------------------


@pytest.mark.parametrize("vector", VECTORS, ids=lambda v: v["name"])
def test_transcript_matches_every_vector(vector):
    transcript = pairing.build_transcript(
        community=vector["community"],
        auth_epoch=vector["pairing_auth_epoch"],
        policy=vector["pairing_policy"],
        device_id=vector["device_id"],
        node_id=vector["node_id"],
        mac=vector["mac"],
        firmware_version=vector["firmware_version"],
        mobile_pub=vector["mobile_pub"],
        device_pub=vector["device_pub"],
        mobile_kem_pub=vector["mobile_kem_pub"],
        kem_ciphertext=vector["kem_ciphertext"],
        mobile_nonce=vector["mobile_nonce"],
        device_nonce=vector["device_nonce"],
    )
    assert transcript == vector["transcript"]
    assert b64(hashlib.sha384(transcript.encode()).digest()) == vector["transcript_hash"]


@pytest.mark.parametrize("vector", VECTORS, ids=lambda v: v["name"])
def test_key_schedule_matches_every_vector(vector):
    tx, rx, session_id = pairing.derive_session_keys(
        bytes.fromhex(vector["ecdh_secret_hex"]),
        bytes.fromhex(vector["kem_secret_hex"]),
        unb64(vector["mobile_nonce"]),
        unb64(vector["device_nonce"]),
        unb64(vector["transcript_hash"]),
    )
    assert tx.hex() == vector["mobile_tx_key_hex"]
    assert rx.hex() == vector["mobile_rx_key_hex"]
    assert b64(session_id) == vector["session_id"]


@pytest.mark.parametrize("vector", VECTORS, ids=lambda v: v["name"])
def test_a_vector_rebuilt_for_its_own_node_id_is_that_vector(vector):
    # for_node_id() makes APP_GADGET: with a vector's own id it has to reproduce the vector's values.
    rebuilt = for_node_id(vector, vector["node_id"])
    assert all(vector[name] == value for name, value in rebuilt.items())
    assert for_node_id(vector, "gadget-000001")["session_id"] != vector["session_id"]


@pytest.mark.parametrize("vector", VECTORS, ids=lambda v: v["name"])
def test_mlkem_values_of_every_vector_belong_together(vector):
    # The device tests are handed each vector's secret and ciphertext
    # (recorded_encapsulation). Mobile's key, made from the vector's seed, is
    # the vector's key and opens that ciphertext to that secret.
    key = mlkem.MLKEM1024PrivateKey.from_seed_bytes(bytes.fromhex(vector["mobile_kem_seed_hex"]))
    assert b64(key.public_key().public_bytes_raw()) == vector["mobile_kem_pub"]
    assert key.decapsulate(unb64(vector["kem_ciphertext"])).hex() == vector["kem_secret_hex"]


def test_transcript_rejects_app_policy_for_official_devices():
    with pytest.raises(ValueError):
        pairing.build_transcript(
            community=False, auth_epoch=1, policy="confirm_app",
            device_id="d", node_id="n", mac="m", firmware_version="1",
            mobile_pub="a", device_pub="b", mobile_kem_pub="f", kem_ciphertext="g",
            mobile_nonce="c", device_nonce="e",
        )


def test_device_info_advertises_community_app_confirmation():
    info = make_device().device_info()
    assert info == {
        "device_id": APP["device_id"],
        "mac": APP["mac"],
        "model": "hatch_link",
        "pairing_protocol": 6,
        "pairing_auth": "none",
        "pairing_auth_epoch": 0,
        "pairing_policy": "confirm_app",
    }


def test_hello_produces_the_vector_pairing_ready():
    ready = make_device().handle_hello(hello())
    assert ready == {
        "type": "pairing_ready",
        "version": 6,
        "device_id": APP["device_id"],
        "node_id": APP["node_id"],
        "mac": APP["mac"],
        "model": "hatch_link",
        "firmware_version": APP["firmware_version"],
        "pairing_auth": "none",
        "pairing_auth_epoch": 0,
        "pairing_policy": "confirm_app",
        "device_pub": APP["device_pub"],
        "kem_ciphertext": APP["kem_ciphertext"],
        "device_nonce": APP["device_nonce"],
        "transcript_hash": APP["transcript_hash"],
        "session_id": APP["session_id"],
    }


def test_full_app_confirmed_handshake():
    device = make_device()
    device.handle_hello(hello())
    assert device.state is PairingState.WAIT_CLIENT_FINISHED

    plaintext = device.decrypt(client_finished_record())
    assert plaintext == APP["client_finished_plaintext"]

    generation = device.handle_client_finished(json.loads(plaintext))
    assert generation
    assert device.confirmed

    mobile = Mobile(APP)
    record = device.encrypt_status("pairing_confirmed", generation)
    assert (record["ciphertext"], record["tag"]) == (
        APP["device_status_ciphertext"], APP["device_status_tag"])
    assert mobile.open(record) == {"type": "status", "status": "pairing_confirmed"}

    scan = device.decrypt(mobile.seal({"action": "wifi_scan"}, counter=1))
    assert json.loads(scan) == {"action": "wifi_scan"}


def test_pairing_confirmed_carries_the_sdk_token():
    token = "mgst_" + "A" * 43
    device = make_device(sdk_token=token)
    device.handle_hello(hello())
    generation = device.handle_client_finished(json.loads(device.decrypt(client_finished_record())))
    mobile = Mobile(APP)
    assert mobile.open(device.encrypt_status("pairing_confirmed", generation)) == {
        "type": "status", "status": "pairing_confirmed", "sdk_token": token,
    }
    assert mobile.open(device.encrypt_status("wifi_connecting", generation)) == {
        "type": "status", "status": "wifi_connecting",
    }


def test_device_records_count_up_from_zero():
    device, mobile, generation = confirmed_device()
    first = device.encrypt_status("pairing_confirmed", generation)
    second = device.encrypt_json('{"type":"wifi_scan_result","networks":[]}', generation)
    assert (first["counter"], second["counter"]) == ("0", "1")
    assert mobile.open(second) == {"type": "wifi_scan_result", "networks": []}


def test_handshake_with_fresh_keys_on_both_sides():
    # Nothing injected: the device makes its own P-384 key and nonce and
    # encapsulates with the library's randomness, as it does when it pairs.
    device = PairingSession(
        node_id="gadget-000001", device_id=APP["device_id"], mac=APP["mac"],
        firmware_version=APP["firmware_version"],
    )
    fresh = FreshMobile()
    ready = device.handle_hello(fresh.hello())
    assert ready["node_id"] == "gadget-000001"
    mobile = fresh.finish(ready)

    command = json.loads(device.decrypt(mobile.seal({"action": "pairing_client_finished"})))
    generation = device.handle_client_finished(command)
    assert mobile.open(device.encrypt_status("pairing_confirmed", generation)) == {
        "type": "status", "status": "pairing_confirmed",
    }
    # Every hello gets an encapsulation of its own.
    assert device.handle_hello(fresh.hello())["kem_ciphertext"] != ready["kem_ciphertext"]


# --- Hello validation -----------------------------------------------------------

MOBILE_PUB = unb64(APP["mobile_pub"])
MOBILE_KEM_PUB = unb64(APP["mobile_kem_pub"])
# A valid point, on P-256.
P256_POINT = "BGsX0fLhLEJH-Lzm5WOkQPJ3A32BLeszoPShOUXYmMKWT-NC4v4af5uO5-tKfA-eFivOM1drMV7Oy7ZAaDe_UfU"


def with_first_coefficient(value: int) -> str:
    """APP's ML-KEM key with its first coefficient, 12 bits, set to ``value``."""
    key = bytearray(MOBILE_KEM_PUB)
    key[0] = value & 0xFF
    key[1] = (key[1] & 0xF0) | (value >> 8)
    return b64(bytes(key))


@pytest.mark.parametrize(
    "overrides",
    [
        {"version": 5},
        {"version": "6"},
        {"version": True},
        {"pairing_auth": "fleet_ecdsa_p256_v1"},
        {"pairing_policy": "confirm_press"},
        {"pairing_policy": None},
        {"mobile_pub": ""},
        {"mobile_pub": b64(b"\x04" + b"\0" * 96)},
        {"mobile_pub": b64(MOBILE_PUB[:-1] + bytes([MOBILE_PUB[-1] ^ 1]))},
        {"mobile_pub": b64(b"\x02" + b"\0" * 48)},
        {"mobile_pub": P256_POINT},
        {"mobile_pub": APP["mobile_pub"] + "="},
        {"mobile_kem_pub": None},
        {"mobile_kem_pub": b64(MOBILE_KEM_PUB[:-1])},
        {"mobile_kem_pub": b64(MOBILE_KEM_PUB + b"\0")},
        {"mobile_kem_pub": FIXTURES["invalid"]["mobile_kem_pub_coefficient_out_of_range"]},
        {"mobile_kem_pub": with_first_coefficient(3329)},
        {"mobile_nonce": b64(b"\0" * 15)},
        {"mobile_nonce": 7},
    ],
)
def test_hello_rejects_invalid_input(overrides):
    device = make_device()
    with pytest.raises(PairingError) as err:
        device.handle_hello(hello(**overrides))
    assert err.value.status == "error_pairing_invalid_hello"
    assert device.state is PairingState.IDLE


def test_hello_takes_an_mlkem_key_with_the_largest_valid_coefficient():
    # FIPS 203 section 7.2: every coefficient is below 3329. One of 3329 is
    # refused (above); one of 3328 is a key like any other.
    ready = make_device().handle_hello(hello(mobile_kem_pub=with_first_coefficient(3328)))
    assert len(unb64(ready["kem_ciphertext"])) == 1568


def test_new_hello_replaces_the_previous_session():
    device, mobile, generation = confirmed_device()
    device.handle_hello(hello())
    assert not device.is_current(generation)
    assert device.state is PairingState.WAIT_CLIENT_FINISHED


# --- Record layer ---------------------------------------------------------------


def expect_decrypt_failure(device: PairingSession, envelope: dict) -> None:
    with pytest.raises(PairingError) as err:
        device.decrypt(envelope)
    assert err.value.status == "error_pairing_decrypt"
    assert device.state is PairingState.IDLE


def test_replayed_record_clears_the_session():
    device, mobile, _ = confirmed_device()
    record = mobile.seal({"action": "wifi_scan"})
    device.decrypt(record)
    expect_decrypt_failure(device, record)


def test_skipped_counter_clears_the_session():
    device, mobile, _ = confirmed_device()
    expect_decrypt_failure(device, mobile.seal({"action": "wifi_scan"}, counter=2))


@pytest.mark.parametrize("counter", ["-1", "+1", " 1", "1.0", "", "18446744073709551616", 1])
def test_malformed_counter_clears_the_session(counter):
    device, mobile, _ = confirmed_device()
    record = mobile.seal({"action": "wifi_scan"})
    record["counter"] = counter
    expect_decrypt_failure(device, record)


def test_tampered_ciphertext_clears_the_session():
    device, mobile, _ = confirmed_device()
    record = mobile.seal({"action": "wifi_scan"})
    raw = bytearray(unb64(record["ciphertext"]))
    raw[0] ^= 1
    record["ciphertext"] = b64(bytes(raw))
    expect_decrypt_failure(device, record)


def test_wrong_session_id_clears_the_session():
    device, mobile, _ = confirmed_device()
    record = mobile.seal({"action": "wifi_scan"})
    record["session_id"] = b64(b"\0" * 16)
    expect_decrypt_failure(device, record)


def test_short_tag_clears_the_session():
    device, mobile, _ = confirmed_device()
    record = mobile.seal({"action": "wifi_scan"})
    record["tag"] = record["tag"][:-2]
    expect_decrypt_failure(device, record)


def test_decrypt_without_session_fails():
    expect_decrypt_failure(make_device(), client_finished_record())


# --- Client finished ------------------------------------------------------------


@pytest.mark.parametrize(
    "command",
    [
        {"action": "wifi_scan"},
        {"action": "pairing_client_finished", "extra": True},
        {"action": "provision_v2", "ssid": "x"},
    ],
)
def test_first_record_must_be_exact_client_finished(command):
    device = make_device()
    device.handle_hello(hello())
    plaintext = device.decrypt(Mobile(APP).seal(command))
    assert device.handle_client_finished(json.loads(plaintext)) == 0
    assert device.state is PairingState.IDLE


def test_client_finished_only_counts_as_the_first_record():
    device, mobile, _ = confirmed_device()
    plaintext = device.decrypt(mobile.seal({"action": "pairing_client_finished"}))
    assert device.handle_client_finished(json.loads(plaintext)) == 0
    assert device.state is PairingState.IDLE


# --- Timeouts and generations ---------------------------------------------------


def test_client_finished_times_out_after_60_seconds():
    clock = FakeClock()
    device = make_device(clock=clock)
    device.handle_hello(hello())
    clock.now += 60.5
    expect_decrypt_failure(device, client_finished_record())


def test_confirmed_session_expires_after_120_seconds():
    clock = FakeClock()
    device, mobile, generation = confirmed_device(clock)
    clock.now += 119
    assert device.confirmed
    clock.now += 2
    assert not device.confirmed
    assert device.encrypt_status("wifi_connected") is None
    assert device.is_current(generation)


def test_stale_generation_cannot_encrypt():
    device, mobile, generation = confirmed_device()
    provisioning = device.mark_provisioning()
    assert provisioning and provisioning != generation
    assert device.encrypt_status("wifi_connecting", generation) is None
    assert mobile.open(device.encrypt_status("wifi_connecting", provisioning)) == {
        "type": "status",
        "status": "wifi_connecting",
    }


def test_provisioning_requires_confirmation():
    device = make_device()
    device.handle_hello(hello())
    assert device.mark_provisioning() == 0


def test_commit_runs_only_for_the_current_provisioning_session():
    clock = FakeClock()
    device, _, _ = confirmed_device(clock)
    generation = device.mark_provisioning()
    committed = []
    assert not device.commit_provisioning(generation + 1, lambda: committed.append(1) or True)
    assert device.commit_provisioning(generation, lambda: committed.append(2) or True)
    assert committed == [2]

    clock.now += 119
    assert device.extend_provisioning(generation)
    clock.now += 119
    assert device.commit_provisioning(generation, lambda: True)
    clock.now += 2
    assert not device.commit_provisioning(generation, lambda: True)


# --- Encoding helpers -----------------------------------------------------------


@pytest.mark.parametrize("text", ["", "a", "ab=c", "ab+c", "ab/c", "a b", 5, None])
def test_b64url_decode_rejects_what_the_firmware_rejects(text):
    with pytest.raises(ValueError):
        pairing.b64url_decode(text)


def test_b64url_round_trip_is_unpadded():
    assert pairing.b64url_encode(b"\xfb\xff") == "-_8"
    assert pairing.b64url_decode("-_8") == b"\xfb\xff"
