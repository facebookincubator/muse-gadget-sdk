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

"""tools/mg_ble_client.py without a radio: its update tool refuses an image that carries a
token and repeats a write until the gadget's press admits it, it keeps the proof record private,
never overwrites a downloaded recording and prints gadget text without control characters,
and its setup and session crypto agree with the vectors and the firmware."""

from __future__ import annotations

import asyncio
import ctypes
import os
import shlex
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import mg_ble_client as C  # noqa: E402
from test_mg_ble import MG, PROTOCOLS, ROOT, SEAL_INCS, SEAL_SRCS, codec_build  # noqa: E402


def _mlkem_missing():
    """Why the client's pairing v6 can't run here (cryptography before 48 has no ML-KEM), or None."""
    try:
        C.mlkem1024_private_key()
    except RuntimeError as e:
        return f"{e} (for the pairing v6 client tests)"
    return None


class SimLinkDevice:
    """The Link setup side of a gadget at community pairing v5 (the Zephyr gadget's) for one
    connection, token-only provision_v2 included; `on_provision` gets each
    accepted provision_v2 (the gadget's commit). press() is the button. Needs
    the cryptography package."""

    def __init__(self, node_id: str, on_provision=None, wifi: str = "none"):
        from cryptography.hazmat.primitives.asymmetric import ec
        from cryptography.hazmat.primitives.serialization import Encoding, PublicFormat

        self.node_id, self.on_provision, self.wifi = node_id, on_provision, wifi
        self.priv = ec.derive_private_key(2, ec.SECP256R1())
        self.pub = C.b64url(self.priv.public_key().public_bytes(Encoding.X962, PublicFormat.UncompressedPoint))
        self.rx = C.SetupReassembler()
        self.notify = None
        self.keys = None
        self.tx_counter = self.rx_counter = 0
        self.mtu_size = 185

    def send(self, obj):
        import json

        for c in C.setup_chunks(json.dumps(obj).encode(), self.mtu_size):
            self.notify(None, bytearray(c))

    def status(self, status):
        import json

        body = json.dumps({"type": "status", "status": status}).encode()
        self.send(C.seal_record(self.keys["rx"], self.keys["session_id"], self.tx_counter, body, 1))
        self.tx_counter += 1

    def press(self):
        self.status("pairing_confirmed")

    def write(self, data: bytes):
        import json

        from cryptography.hazmat.primitives.asymmetric import ec

        msg = self.rx.feed(bytes(data))
        if msg is None:
            return
        m = json.loads(msg)
        act = m.get("action")
        if act == "get_device_info":
            self.send({"type": "device_info", "node_id": self.node_id, "pairing_protocol": 5, "pairing_auth": "none",
                       "pairing_policy": "confirm_press", "mgcommands": 1, "wifi": self.wifi})
        elif act == "pairing_client_hello":
            dn = bytes(range(16, 32))
            ready = {"type": "pairing_ready", "version": 5, "device_id": "hatch-link:02:00:00:00:00:01",
                     "node_id": self.node_id, "mac": "02:00:00:00:00:01", "model": "hatch_link",
                     "firmware_version": "1.0.0", "pairing_auth": "none", "pairing_auth_epoch": 0,
                     "pairing_policy": "confirm_press", "device_pub": self.pub, "device_nonce": C.b64url(dn)}
            th = C.hashlib.sha256(C.pairing_transcript(ready, m["mobile_pub"], m["mobile_nonce"]).encode()).digest()
            peer = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), C.unb64url(m["mobile_pub"]))
            keys = C.pairing_keys(self.priv.exchange(ec.ECDH(), peer), C.unb64url(m["mobile_nonce"]), dn, th)
            self.keys = {"rx": keys["rx"], "tx": keys["tx"], "session_id": keys["session_id"]}
            self.tx_counter = self.rx_counter = 0   # every hello starts a session
            self.send(dict(ready, transcript_hash=C.b64url(th), session_id=keys["session_id"]))
        elif act == "pairing_encrypted":
            plain = json.loads(C.open_record(self.keys["tx"], self.keys["session_id"], self.rx_counter, m,
                                             direction=0))
            self.rx_counter += 1
            if plain["action"] == "pairing_client_finished":
                self.status("confirm_required")
            elif plain["action"] == "provision_v2":
                if self.on_provision:
                    self.on_provision(plain)
                self.status("auth_ok")


class MgBleClientTest(unittest.TestCase):
    def test_gadget_text_is_printed_without_control_characters(self) -> None:
        """Advertised names and Nordic UART lines can't drive the terminal: control characters but \\n and \\t
        are shown as \\xNN (a carriage return is dropped)."""
        seen: dict = {}
        C.note_advertisement(seen, "AA:01", "MuseGadget-\x1b[2J\x1b]0;x\x07A1\u009b", -50, [])
        self.assertEqual(seen["AA:01"]["name"], "MuseGadget-\\x1b[2J\\x1b]0;x\\x07A1\\x9b")
        g = C.Gadget(None, verbose=False)
        g._on_nus(None, bytearray(b"mg.ble: link ready\r\n\x1b[31mred\x08\tok\n"))
        self.assertEqual("".join(g.nus), "mg.ble: link ready\n\\x1b[31mred\\x08\tok\n")
        self.assertEqual(C.printable("caf\u00e9 \u2713"), "caf\u00e9 \u2713")   # printable text is kept as is
        # Bidi overrides and zero-width characters can reorder or hide text: shown, not passed through.
        self.assertEqual(C.printable("a\u202eb\u200bc\u2066d"), "a\\u202eb\\u200bc\\u2066d")

    def test_proof_record_is_private(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            old = os.environ.get("MG_BLE_CLIENT_HOME")
            os.environ["MG_BLE_CLIENT_HOME"] = str(Path(tmp) / "home")
            try:
                k = bytes(range(32))
                path = C.save_proof_record("AB:CD/12-34", "gadget-a7f5b4", k, "bench-access-x")
                self.assertEqual(path.stat().st_mode & 0o777, 0o600)
                self.assertEqual(path.parent.stat().st_mode & 0o777, 0o700)
                self.assertNotIn("bench-access-x", path.read_text())   # the key, never the token
                rec = C.load_proof_record("ab:cd/12-34")
                self.assertEqual((rec["proof_key"], rec["node_id"]), (k, "gadget-a7f5b4"))
                self.assertIsNone(C.load_proof_record("other"))
            finally:
                if old is None:
                    os.environ.pop("MG_BLE_CLIENT_HOME", None)
                else:
                    os.environ["MG_BLE_CLIENT_HOME"] = old

    def test_setup_crypto_against_link_vectors(self) -> None:
        try:
            import cryptography  # noqa: F401
        except ImportError:
            self.skipTest("pip install cryptography for the Link setup client tests")
        import json
        v = next(x for x in json.loads((ROOT / "tests/vectors/link_pairing_v5.json").read_text())["vectors"]
                 if x["name"] == "community_gadget_v5")
        s = C.PairingSession(None, private_value=int(v["mobile_private_scalar_hex"], 16),
                             mobile_nonce=C.unb64url(v["mobile_nonce"]))
        self.assertEqual(s.mobile_pub, v["mobile_pub"])
        transcript = C.pairing_transcript(v, s.mobile_pub, v["mobile_nonce"])
        self.assertEqual(transcript, v["transcript"])
        th = C.hashlib.sha256(transcript.encode()).digest()
        self.assertEqual(C.b64url(th), v["transcript_hash"])
        keys = C.pairing_keys(bytes.fromhex(v["ecdh_secret_hex"]), C.unb64url(v["mobile_nonce"]),
                              C.unb64url(v["device_nonce"]), th)
        self.assertEqual(keys["session_secret"].hex(), v["session_secret_hex"])
        self.assertEqual(keys["tx"].hex(), v["mobile_tx_key_hex"])
        self.assertEqual(keys["rx"].hex(), v["mobile_rx_key_hex"])
        self.assertEqual(keys["session_id"], v["session_id"])
        self.assertEqual(C.record_aad(keys["session_id"], 0, 0).decode(), v["client_finished_aad"])
        env = C.seal_record(keys["tx"], keys["session_id"], 0, v["client_finished_plaintext"].encode())
        self.assertEqual((env["ciphertext"], env["tag"]), (v["client_finished_ciphertext"], v["client_finished_tag"]))
        self.assertEqual(env["action"], "pairing_encrypted")
        # The whole pairing_ready check, ECDH included.
        ready = dict(type="pairing_ready", version=5, pairing_auth="none", pairing_auth_epoch=0,
                     pairing_policy="confirm_press", transcript_hash=v["transcript_hash"],
                     session_id=v["session_id"], **{k: v[k] for k in ("device_id", "node_id", "mac", "model",
                                                                       "firmware_version", "device_pub",
                                                                       "device_nonce")})
        s.accept_ready(ready)
        self.assertEqual(s.keys["tx"].hex(), v["mobile_tx_key_hex"])
        with self.assertRaises(RuntimeError):
            s.accept_ready(dict(ready, transcript_hash=C.b64url(bytes(32))))
        # Records the device seals (direction 1) open, and only with the right counter.
        dev = C.seal_record(keys["rx"], keys["session_id"], 0, b'{"type":"status"}', direction=1)
        self.assertEqual(C.open_record(keys["rx"], keys["session_id"], 0, dev), b'{"type":"status"}')
        with self.assertRaises(ValueError):
            C.open_record(keys["rx"], keys["session_id"], 1, dev)

    def test_setup_crypto_against_link_v6_vectors(self) -> None:
        # Pairing v6 (P-384 and ML-KEM-1024) from the mobile side, against the shared fixtures: the hello, the
        # transcript, the decapsulation, the keys, both first records.
        missing = _mlkem_missing()
        if missing:
            self.skipTest(missing)
        import json
        fixtures = json.loads((ROOT / "tests/vectors/link_pairing_v6.json").read_text())
        v = next(x for x in fixtures["vectors"] if x["name"] == "community_v6")

        def session():
            return C.PairingSession(None, private_value=int(v["mobile_private_scalar_hex"], 16),
                                    mobile_nonce=C.unb64url(v["mobile_nonce"]), version=6,
                                    kem_seed=bytes.fromhex(v["mobile_kem_seed_hex"]))

        s = session()
        self.assertEqual((s.mobile_pub, s.mobile_kem_pub), (v["mobile_pub"], v["mobile_kem_pub"]))
        self.assertEqual(s.hello(), {"action": "pairing_client_hello", "version": 6, "pairing_auth": "none",
                                     "pairing_policy": "confirm_press", "mobile_pub": v["mobile_pub"],
                                     "mobile_kem_pub": v["mobile_kem_pub"], "mobile_nonce": v["mobile_nonce"]})
        transcript = C.pairing_transcript(v, s.mobile_pub, v["mobile_nonce"], s.mobile_kem_pub)
        self.assertEqual(transcript, v["transcript"])
        th = C.hashlib.sha384(transcript.encode()).digest()
        self.assertEqual(C.b64url(th), v["transcript_hash"])
        keys = C.pairing_keys_v6(bytes.fromhex(v["ecdh_secret_hex"]), bytes.fromhex(v["kem_secret_hex"]),
                                 C.unb64url(v["mobile_nonce"]), C.unb64url(v["device_nonce"]), th)
        self.assertEqual(keys["session_secret"].hex(), v["session_secret_hex"])
        self.assertEqual(keys["tx"].hex(), v["mobile_tx_key_hex"])
        self.assertEqual(keys["rx"].hex(), v["mobile_rx_key_hex"])
        self.assertEqual(keys["session_id"], v["session_id"])
        env = C.seal_record(keys["tx"], keys["session_id"], 0, v["client_finished_plaintext"].encode())
        self.assertEqual((env["ciphertext"], env["tag"]), (v["client_finished_ciphertext"], v["client_finished_tag"]))
        # The whole pairing_ready check: ECDH, the decapsulation, the session id.
        ready = dict(type="pairing_ready", version=6, pairing_auth="none", pairing_auth_epoch=0,
                     pairing_policy="confirm_press", transcript_hash=v["transcript_hash"],
                     session_id=v["session_id"], **{k: v[k] for k in ("device_id", "node_id", "mac", "model",
                                                                       "firmware_version", "device_pub",
                                                                       "kem_ciphertext", "device_nonce")})
        s.accept_ready(ready)
        self.assertEqual((s.keys["tx"].hex(), s.keys["rx"].hex()), (v["mobile_tx_key_hex"], v["mobile_rx_key_hex"]))
        # The device's first record opens with them.
        status = {"type": "pairing_encrypted", "session_id": v["session_id"], "counter": "0",
                  "ciphertext": v["device_status_ciphertext"], "tag": v["device_status_tag"]}
        self.assertEqual(s.open(status), json.loads(v["device_status_plaintext"]))
        # The ML-KEM key decapsulates once: the same reply again is refused.
        with self.assertRaises(RuntimeError):
            s.accept_ready(ready)
        # Refused: another version's reply, a changed transcript hash, a P-256 point, a short ciphertext, and a
        # ciphertext that decapsulates to another secret (the session id then differs).
        p256 = json.loads((ROOT / "tests/vectors/link_pairing_v5.json").read_text())["vectors"][0]["device_pub"]
        changed = bytearray(C.unb64url(v["kem_ciphertext"]))
        changed[0] ^= 1
        for bad in (dict(ready, version=5), dict(ready, transcript_hash=C.b64url(bytes(48))),
                    dict(ready, device_pub=p256), dict(ready, kem_ciphertext=C.b64url(bytes(changed[:-1]))),
                    {k: ready[k] for k in ready if k != "kem_ciphertext"}):
            with self.assertRaises(RuntimeError):
                session().accept_ready(bad)
        tampered = dict(ready, kem_ciphertext=C.b64url(bytes(changed)))
        tampered["transcript_hash"] = C.b64url(C.hashlib.sha384(C.pairing_transcript(
            tampered, s.mobile_pub, v["mobile_nonce"], s.mobile_kem_pub).encode()).digest())
        with self.assertRaisesRegex(RuntimeError, "session id mismatch"):
            session().accept_ready(tampered)

    def test_setup_flow_against_a_simulated_device(self) -> None:
        try:
            from cryptography.hazmat.primitives.asymmetric import ec
            from cryptography.hazmat.primitives.serialization import Encoding, PublicFormat
        except ImportError:
            self.skipTest("pip install cryptography for the Link setup client tests")
        import json

        class Device:
            """The device side of link_pairing.c for one setup, plus a token-only provision_v2: pairing v5, or v6
            as the ESP32 firmware speaks it."""

            def __init__(self, wifi="none", version=5):
                self.wifi, self.version, self.got, self.notify, self.hello = wifi, version, None, None, None
                self.curve = ec.SECP384R1() if version == 6 else ec.SECP256R1()
                self.priv = ec.derive_private_key(2, self.curve)
                self.pub = C.b64url(self.priv.public_key().public_bytes(Encoding.X962,
                                                                        PublicFormat.UncompressedPoint))
                self.rx = C.SetupReassembler()
                self.tx_counter = self.rx_counter = 0
                self.mtu_size = 185

            def send(self, obj):
                for c in C.setup_chunks(json.dumps(obj).encode(), self.mtu_size):
                    self.notify(None, bytearray(c))

            def status(self, status):
                body = json.dumps({"type": "status", "status": status}).encode()
                self.send(C.seal_record(self.keys["rx"], self.keys["session_id"], self.tx_counter, body, 1))
                self.tx_counter += 1

            async def start_notify(self, uuid, cb):
                assert uuid == C.SETUP_TX_UUID
                self.notify = cb

            async def write_gatt_char(self, uuid, data, response=False):
                assert uuid == C.SETUP_RX_UUID
                msg = self.rx.feed(bytes(data))
                if msg is None:
                    return
                m = json.loads(msg)
                act = m.get("action")
                if act == "get_device_info":
                    info = {"type": "device_info", "node_id": "gadget-000001", "pairing_protocol": self.version,
                            "pairing_auth": "none", "pairing_policy": "confirm_press", "mgcommands": 1}
                    if self.wifi != "required":
                        info["wifi"] = self.wifi
                    self.send(info)
                elif act == "pairing_client_hello":
                    self.hello = m
                    dn = bytes(range(16, 32))
                    ready = {"type": "pairing_ready", "version": self.version,
                             "device_id": "hatch-link:02:00:00:00:00:01",
                             "node_id": "gadget-000001", "mac": "02:00:00:00:00:01", "model": "hatch_link",
                             "firmware_version": "1.0.0", "pairing_auth": "none", "pairing_auth_epoch": 0,
                             "pairing_policy": "confirm_press", "device_pub": self.pub, "device_nonce": C.b64url(dn)}
                    peer = ec.EllipticCurvePublicKey.from_encoded_point(self.curve, C.unb64url(m["mobile_pub"]))
                    ecdh = self.priv.exchange(ec.ECDH(), peer)
                    if self.version == 6:
                        from cryptography.hazmat.primitives.asymmetric import mlkem

                        # The device only encapsulates, to the hello's key.
                        kem_secret, ciphertext = mlkem.MLKEM1024PublicKey.from_public_bytes(
                            C.unb64url(m["mobile_kem_pub"])).encapsulate()
                        ready["kem_ciphertext"] = C.b64url(ciphertext)
                        th = C.hashlib.sha384(C.pairing_transcript(ready, m["mobile_pub"], m["mobile_nonce"],
                                                                   m["mobile_kem_pub"]).encode()).digest()
                        keys = C.pairing_keys_v6(ecdh, kem_secret, C.unb64url(m["mobile_nonce"]), dn, th)
                    else:
                        th = C.hashlib.sha256(C.pairing_transcript(ready, m["mobile_pub"], m["mobile_nonce"])
                                              .encode()).digest()
                        keys = C.pairing_keys(ecdh, C.unb64url(m["mobile_nonce"]), dn, th)
                    # The device's rx is the mobile's tx.
                    self.keys = {"rx": keys["rx"], "tx": keys["tx"], "session_id": keys["session_id"]}
                    self.send(dict(ready, transcript_hash=C.b64url(th), session_id=keys["session_id"]))
                elif act == "pairing_encrypted":
                    plain = json.loads(C.open_record(self.keys["tx"], self.keys["session_id"], self.rx_counter,
                                                     m, direction=0))
                    self.rx_counter += 1
                    if plain["action"] == "pairing_client_finished":
                        self.status("confirm_required")
                    elif plain["action"] == "provision_v2":
                        assert "ssid" not in plain and plain["token_type"] == "device"
                        self.got = plain
                        self.status("auth_ok")

        async def run(dev):
            link = C.SetupLink(dev)
            await link.start()
            prompts = []

            def press(msg):
                prompts.append(msg)
                dev.status("pairing_confirmed")   # the button

            got = await C.setup_flow(link, "bench-access-1", "bench-refresh-1", prompt=press)
            return got, prompts

        # The client speaks the version the device reports (pairing_protocol): v5 to the
        # Zephyr gadget and the portable core, v6 to the ESP32 firmware.
        for version in (5, 6):
            with self.subTest(pairing=version):
                if version == 6 and _mlkem_missing():
                    self.skipTest(_mlkem_missing())
                dev = Device(version=version)
                got, prompts = asyncio.run(run(dev))
                self.assertEqual(len(prompts), 1)
                self.assertIn("press", prompts[0])
                self.assertEqual(dev.hello["version"], version)
                self.assertEqual("mobile_kem_pub" in dev.hello, version == 6)
                self.assertEqual(len(C.unb64url(dev.hello["mobile_pub"])), 97 if version == 6 else 65)
                self.assertEqual(dev.got["access_token"], "bench-access-1")
                self.assertEqual(dev.got["refresh_token"], "bench-refresh-1")
                self.assertEqual((got["node_id"], got["wifi"], got["mgcommands"]), ("gadget-000001", "none", True))
                self.assertEqual(got["proof_key"], C.proof_key("bench-access-1", "gadget-000001"))
        # A version the client doesn't know is refused before any hello.
        dev = Device(version=7)
        with self.assertRaisesRegex(RuntimeError, "v5 or v6"):
            asyncio.run(run(dev))
        self.assertIsNone(dev.hello)

        # --confirm-serial: the console presses the button and nobody is prompted.
        import tty

        master, slave = os.openpty()
        tty.setraw(slave)
        self.addCleanup(os.close, slave)
        self.addCleanup(os.close, master)
        seen = []

        def console():
            line = os.read(master, 64)
            seen.append(line)
            os.write(master, b"@pair.confirm confirmed\n")

        async def run_serial(dev):
            link = C.SetupLink(dev)
            await link.start()
            confirm = C.serial_confirm(os.ttyname(slave))

            async def press_over_serial():
                ok = await confirm()
                if ok:
                    dev.status("pairing_confirmed")   # what the press does on the device
                return ok

            return await C.setup_flow(link, "bench-access-2", "bench-refresh-2",
                                      prompt=lambda m: self.fail(f"prompted: {m}"), confirm=press_over_serial)

        import threading
        threading.Thread(target=console, daemon=True).start()
        dev = Device()
        got = asyncio.run(run_serial(dev))
        self.assertEqual(seen, [b">pair.confirm\n"])
        self.assertEqual(dev.got["access_token"], "bench-access-2")
        self.assertIsNone(C.serial_confirm(None))
        # A device that needs Wi-Fi isn't set up token-only.
        with self.assertRaises(RuntimeError):
            asyncio.run(run(Device(wifi="required")))

    async def _reprovision(self, fake, client, g) -> None:
        """Gadget setup v2: reprovision_flow on one connection against the firmware's
        own token proof code. The simulated Link side's commit hands the protocol code
        the new key, as the gadget's provisioning commit does; the old key must then
        fail the proof and the new one match."""
        try:
            import cryptography  # noqa: F401
        except ImportError:
            return   # the Link side needs it; the rest of _play doesn't
        node = "gadget-a7f5b4"

        def commit(plain):
            k = C.proof_key(plain["access_token"], node)
            fake.fake_set_proof_key((ctypes.c_ubyte * 32).from_buffer_copy(k))

        client.setup = SimLinkDevice(node, on_provision=commit)
        link = C.SetupLink(client)
        await link.start()
        old = C.proof_key("bench-access-first", node)
        fake.fake_set_proof_key((ctypes.c_ubyte * 32).from_buffer_copy(old))   # set up already
        prompts = []

        def press(msg):
            prompts.append(msg)
            client.setup.press()

        got = await C.reprovision_flow(link, g, old, "bench-access-second", "bench-refresh-second", prompt=press)
        self.assertEqual(len(prompts), 1, "the confirmation is asked for again")
        self.assertIn("never the talk key", prompts[0], "a set-up gadget's re-setup isn't confirmed by the talk key")
        self.assertEqual((got["proof_before"], got["proof_old"], got["proof_new"]),
                         ("match", "device_mac_mismatch", "match"))
        self.assertTrue(got["ok"])
        self.assertEqual(got["proof_key"], C.proof_key("bench-access-second", node))
        # A gadget that kept its old key (old firmware, or a failed commit) is caught.
        client.setup.on_provision = None
        got = await C.reprovision_flow(link, g, got["proof_key"], "bench-access-third", "r", prompt=press)
        self.assertEqual((got["proof_old"], got["proof_new"]), ("match", "device_mac_mismatch"))
        self.assertFalse(got["ok"])
        fake.fake_set_proof_key((ctypes.c_ubyte * 32).from_buffer_copy(old))
        self.assertEqual(await C.run_proof(g, old, clear=True), "match")   # back as it was

    def _fake_lib(self, tmp: str) -> ctypes.CDLL:
        """tests/mg_fake_gadget.c on the firmware's protocol, session and playback code, as a library."""
        srcs, defs, incs = codec_build(False)
        lib = Path(tmp) / ("fake.dylib" if sys.platform == "darwin" else "fake.so")
        cc = shlex.split(os.environ.get("CC", "cc"))
        cmd = [*cc, "-std=c11", "-D_DEFAULT_SOURCE", "-O1", "-shared", "-fPIC", "-w", *[f"-D{d}" for d in defs]]
        for inc in (MG, MG / "include", ROOT / "components/muse_vstream/include", PROTOCOLS, *incs, *SEAL_INCS):
            cmd += ["-I", str(inc)]
        cmd += [str(ROOT / "tests/mg_fake_gadget.c"), str(ROOT / "tests/mg_token_proof_ref.c"), *map(str, SEAL_SRCS),
                *(str(MG / f) for f in ("mg_proto.c", "mg_session.c", "mg_ui.c", "mg_play.c", "mg_resample.c", "mg_codec.c",
                                        "mg_queue.c")), str(ROOT / "components/muse_vstream/muse_vstream.c"), *map(str, srcs),
                "-lm", "-o", str(lib)]
        r = subprocess.run(cmd, capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr[-4000:])
        return ctypes.CDLL(str(lib))

    def test_sealed_session_against_the_firmware(self) -> None:
        """The sealed session against the firmware's own session code (mg_proto.c, mg_session.c): no hello before a
        proof, the sealed hello and its credentials after one, and the sealed clear. No radio, no hardware."""
        with tempfile.TemporaryDirectory(prefix="mg-fake-") as tmp:
            asyncio.run(self._sealed(self._fake_lib(tmp)))

    async def _sealed(self, fake) -> None:
        CB = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.POINTER(ctypes.c_ubyte), ctypes.c_int)
        uuids = {C.P["MG_CONTROL_UUID"]: 0, C.P["MG_DATA_UUID"]: 1}
        names = {0: C.P["MG_CONTROL_UUID"], 1: C.P["MG_DATA_UUID"]}

        class FakeClient:
            mtu_size = 247

            def __init__(self):
                self.handlers = {}

            async def start_notify(self, uuid, cb):
                self.handlers[uuid] = cb

            async def write_gatt_char(self, uuid, data, response=False):
                buf = (ctypes.c_ubyte * len(data)).from_buffer_copy(bytes(data))
                fake.fake_write(uuids[uuid], buf, len(data))

        client = FakeClient()
        g = C.Gadget(client, verbose=False)
        await g.start()
        notify = CB(lambda ch, d, n: client.handlers[names[ch]](None, bytearray(d[:n])))
        nus = CB(lambda ch, d, n: None)
        node, k = "gadget-a7f5b4", C.proof_key("bench-access-0123", "gadget-a7f5b4")

        fake.fake_session(1)
        fake.fake_init(3072, 247, notify, nus)
        fake.fake_set_proof_key((ctypes.c_ubyte * 32).from_buffer_copy(k))
        st = await g.status()
        self.assertIn(C.P["mg_command_session"], st["commands"])
        with self.assertRaises(RuntimeError):
            await C.sealed_hello(g, k, node)   # no proof on this connection yet
        self.assertEqual(await C.run_proof(g, k), "match")
        s = await C.sealed_hello(g, k, node)
        self.assertTrue(s.echoed & C.P["mg_session_hello_flag_sealed"])
        self.assertIn("access_token", s.fields)
        self.assertEqual([p for p in g.drain() if p[0] == C.P["mg_command_error"]], [])

        # A gadget that declares sealed_clear: the unsealed clear is refused and erases nothing; the sealed
        # mg_session_clear after a match erases, and the gadget's sealed answer says so.
        fake.fake_sealed_clear(1)
        fake.fake_init(3072, 247, notify, nus)
        g.drain()
        st = await g.status()
        self.assertTrue(st["typed"][C.P["mg_command_session"]][0] & C.P["mg_session_cap_sealed_clear"])
        with self.assertRaisesRegex(RuntimeError, "insecure"):
            await C.run_proof(g, k, clear=True)
        self.assertEqual(fake.fake_proof_clears(), 0)
        self.assertEqual(await C.run_proof(g, k), "match")
        self.assertTrue(await C.sealed_clear(g, k, node))
        self.assertEqual(fake.fake_proof_clears(), 1)
        self.assertEqual(await C.run_proof(g, k), "not_found")
        fake.fake_sealed_clear(0)
        fake.fake_session(0)

    def test_proof_and_settings_against_the_firmware(self) -> None:
        """The client's settings, token proof, clear and re-provisioning against the firmware's own protocol code."""
        with tempfile.TemporaryDirectory(prefix="mg-fake-") as tmp:
            asyncio.run(self._against_firmware(self._fake_lib(tmp)))

    async def _against_firmware(self, fake) -> None:
        CB = ctypes.CFUNCTYPE(None, ctypes.c_int, ctypes.POINTER(ctypes.c_ubyte), ctypes.c_int)
        uuids = {C.P["MG_CONTROL_UUID"]: 0, C.P["MG_DATA_UUID"]: 1}

        class FakeClient:
            mtu_size = 247

            def __init__(self):
                self.handlers = {}
                self.setup = None   # a SimLinkDevice on the same connection, for Link setup

            async def start_notify(self, uuid, cb):
                self.handlers[uuid] = cb
                if uuid == C.SETUP_TX_UUID:
                    self.setup.notify = cb

            async def write_gatt_char(self, uuid, data, response=False):
                if uuid == C.SETUP_RX_UUID:
                    self.setup.write(data)
                    return
                buf = (ctypes.c_ubyte * len(data)).from_buffer_copy(bytes(data))
                fake.fake_write(uuids[uuid], buf, len(data))

        client = FakeClient()
        g = C.Gadget(client, verbose=False)
        await g.start()
        names = {0: C.P["MG_CONTROL_UUID"], 1: C.P["MG_DATA_UUID"]}
        notify = CB(lambda ch, d, n: client.handlers[names[ch]](None, bytearray(d[:n])))
        nus = CB(lambda ch, d, n: g._on_nus(None, bytearray(d[:n]) + b"\n"))
        fake.fake_init(3072, 247, notify, nus)
        # The typed settings list: what a C6-like board accepts, no haptics.
        st = await g.status()
        self.assertEqual(st["settings"], [0, 2, 7, 10, 19])   # 19: who is connected (18 reserved)
        # The client named its app right after request_status (listed), on the firmware's own protocol code.
        self.assertTrue(g.identified)
        await g.send(C.P["mg_command_get_settings"], 19)
        self.assertEqual(C.parse_client_settings(await g.expect(C.P["mg_command_get_settings"])),
                         {"client_app": ("mg_ble_client", C.client_version())})
        await g.identify("v\u2019 2")
        await g.send(C.P["mg_command_get_settings"], 19)
        who = C.parse_client_settings(await g.expect(C.P["mg_command_get_settings"]))
        self.assertEqual(who, {"client_app": ("mg_ble_client", "v\u2019 2")})
        self.assertIn(C.P["mg_command_assistant_state"], st["commands"])
        self.assertEqual(await C.set_setting(g, "haptics_enabled", 1) != [], True)
        await g.send(C.P["mg_command_assistant_state"], C.assistant_state("responding"))
        self.assertEqual(fake.fake_assistant(), 3)
        # Face lines on the log mirror are picked out whole, across notifications.
        g.face_log = True
        g._on_nus(None, bytearray(b"I (1) mg.face: face thi"))
        g._on_nus(None, bytearray(b"nking\nI (2) mg.play: x\n"))
        self.assertEqual(g.faces, ["thinking"])
        g.face_log = False
        # The token proof against the firmware's own protocol code: no key, a match, a
        # wrong key (the device's MAC is caught before any confirm), then clear.
        self.assertIn(C.P["mg_command_token_proof"], st["commands"])
        k = C.proof_key("bench-access-0123", "gadget-a7f5b4")
        self.assertEqual(await C.run_proof(g, k), "not_found")
        key = (ctypes.c_ubyte * 32).from_buffer_copy(k)
        fake.fake_set_proof_key(key)
        self.assertEqual(await C.run_proof(g, k), "match")
        self.assertEqual(await C.run_proof(g, C.proof_key("other-token", "gadget-a7f5b4")),
                         "device_mac_mismatch")
        self.assertEqual(await C.run_proof(g, k, clear=True), "match")
        self.assertEqual(fake.fake_proof_clears(), 1)
        self.assertEqual(await C.run_proof(g, k), "not_found")   # the fake forgot its key
        await self._reprovision(fake, client, g)
        # speaker_volume: read, turn the speaker off, out of range refused.
        self.assertEqual(await C.get_setting(g, "speaker_volume"), 70)
        self.assertEqual(await C.set_setting(g, "speaker_volume", 0), [])
        self.assertEqual(await C.get_setting(g, "speaker_volume"), 0)
        self.assertIn("error", " ".join(await C.set_setting(g, "speaker_volume", 101)))
        self.assertEqual(await C.set_setting(g, "speaker_volume", 60), [])
        # Push-to-talk during playback: the device ends it with stop_streaming drop.
        g.stops.clear()
        await client.write_gatt_char(C.P["MG_CONTROL_UUID"], C.start_streaming(1, 16000))
        await asyncio.sleep(0.05)
        fake.fake_claim(1)
        self.assertEqual([s[1] for s in g.stops], [C.P["mg_stream_audio_buffer_drop"]])
        await client.write_gatt_char(C.P["MG_CONTROL_UUID"], C.start_streaming(1, 16000))
        self.assertTrue(any("busy" in e for e in g.stream_errors))
        fake.fake_claim(0)


    def test_a_sealed_message_is_bounded_before_any_tag_check(self):
        ses, cred = C.P["mg_command_session"], C.P["mg_session_credentials"]
        first, last = C.P["mg_session_flag_first"], C.P["mg_session_flag_last"]

        class G:
            def __init__(self, frags):
                self.frags = list(frags)

            async def expect(self, command, timeout=3.0, sub=None):
                if not self.frags:
                    raise TimeoutError("none")
                return self.frags.pop(0)

        def frag(fl, body, total=None):
            head = bytes([ses, cred, fl]) + (total.to_bytes(4, "little") if total is not None else b"")
            return head + body

        def read(*frags):
            return asyncio.run(C.read_sealed_message(G(frags), cred, 30))
        self.assertEqual(read(frag(first, b"a" * 20, 25), frag(last, b"b" * 5)), b"a" * 20 + b"b" * 5)
        bad = [
            [frag(last, b"x")],                                   # a continuation with no first
            [frag(first | last, b"x" * 31, 31)],                  # over the cap
            [frag(first, b"x" * 10, 12), frag(last, b"y" * 5)],   # past the total
            [frag(first, b"x" * 10, 20), frag(first, b"y" * 10, 20)],
            [frag(first, b"x" * 10, 20), frag(last, b"y" * 5)],   # short of it
            [bytes([ses, cred])],                                 # no flags byte
        ]
        for frags in bad:
            with self.assertRaises(RuntimeError, msg=frags):
                read(*frags)
        with self.assertRaises(TimeoutError):
            read(frag(first, b"x" * 10, 20))


SMP_SERVICE = "8d53dc1d-1db7-4cd3-868b-8a527460aa84"
SMP_CHAR = "da2e7828-fbce-4e01-ae9e-261174997c48"


class FakeBleak:
    """bleak against one gadget's GATT database (the musegadgets service and SMP's), keeping bleak's service
    filter: a BleakClient opened with services=[...] discovers only those (CoreBluetooth discovers only them,
    BlueZ's backend leaves the rest out of its collection), and start_notify on a characteristic it didn't
    discover raises, as bleak's does."""

    GATT = {C.P["MG_SERVICE_UUID"].lower(): [C.P["MG_CONTROL_UUID"].lower(), C.P["MG_DATA_UUID"].lower()],
            SMP_SERVICE: [SMP_CHAR]}

    def __init__(self):
        import types

        fake = self
        self.opened: list = []

        try:
            from bleak.backends.device import BLEDevice
            device = BLEDevice("AA:BB:CC:DD:EE:FF", "MuseGadget-XN54-DDEEFF", None)
        except ImportError:
            device = types.SimpleNamespace(address="AA:BB:CC:DD:EE:FF", name="MuseGadget-XN54-DDEEFF")

        class Char:
            def __init__(self, uuid):
                self.uuid = uuid
                self.max_write_without_response_size = 244

        class Services:
            def __init__(self, chars):
                self.chars = chars

            def get_characteristic(self, uuid):
                return self.chars.get(str(uuid).lower())

        class Backend:
            pass

        class BleakClient:
            def __init__(self, dev, services=None, timeout=10.0, disconnected_callback=None, **kwargs):
                self.address = dev.address
                self.filter = None if services is None else {str(u).lower() for u in services}
                self.services = None
                self._backend = Backend()
                self.mtu_size = 247
                self.notifying: list[str] = []
                fake.opened.append(self)

            async def connect(self):
                self.services = Services({c: Char(c) for svc, chars in fake.GATT.items()
                                          if self.filter is None or svc in self.filter for c in chars})

            async def start_notify(self, uuid, callback):
                if self.services.get_characteristic(uuid) is None:
                    raise ValueError(f"Characteristic {uuid} was not found!")
                self.notifying.append(str(uuid).lower())

            async def disconnect(self):
                pass

        class BleakScanner:
            @staticmethod
            async def find_device_by_address(address, timeout=10.0):
                return device if address == device.address else None

        self.BleakClient, self.BleakScanner = BleakClient, BleakScanner
        self.module = types.SimpleNamespace(BleakClient=BleakClient, BleakScanner=BleakScanner)

    def __enter__(self):
        # smpclient's BLE transport took its names from bleak at import: they're swapped too.
        self.smpble = sys.modules.get("smpclient.transport.ble")
        if self.smpble is not None:
            self.smpble_saved = (self.smpble.BleakClient, self.smpble.BleakScanner)
            self.smpble.BleakClient, self.smpble.BleakScanner = self.BleakClient, self.BleakScanner
        self.saved = sys.modules.get("bleak")
        sys.modules["bleak"] = self.module
        return self

    def __exit__(self, *exc):
        if self.saved is None:
            del sys.modules["bleak"]
        else:
            sys.modules["bleak"] = self.saved
        if self.smpble is not None:
            self.smpble.BleakClient, self.smpble.BleakScanner = self.smpble_saved
        return False


class SmpProvesFirst(unittest.TestCase):
    """A set-up gadget takes SMP update writes only on a token-proven connection, so `dfu` proves on the
    SMP client's own BLE connection, with the saved proof record, before its first write. That connection
    has to reach MG Control as well as SMP: FakeBleak keeps bleak's service filter."""

    ADDR = "AA:BB:CC:DD:EE:FF"

    @staticmethod
    def smp(client):
        import types
        return types.SimpleNamespace(_transport=types.SimpleNamespace(_client=client))

    def prove(self, smp, record, result="match", unproven=False):
        calls = []

        async def fake_proof(g, k, clear=False):
            calls.append(("proof", g.client is smp._transport._client, k))
            return result

        saved = (C.load_proof_record, C.run_proof)
        C.load_proof_record = lambda addr: record
        C.run_proof = fake_proof
        try:
            return asyncio.run(C.smp_prove(smp, self.ADDR, unproven)), calls
        finally:
            C.load_proof_record, C.run_proof = saved

    def run_prove(self, record, result="match", unproven=False):
        with FakeBleak() as fb:
            client = asyncio.run(C.ble_open(self.ADDR, 1.0))
        self.assertIsNone(client.filter, "the connection discovers every service")
        r, calls = self.prove(self.smp(client), record, result, unproven)
        return r, calls, fb, client

    def test_no_record_stops_unless_unproven(self):
        with self.assertRaises(SystemExit):
            self.run_prove(None)
        self.assertEqual(self.run_prove(None, unproven=True)[:2], ("unproven", []))

    def test_anything_but_a_match_stops_before_any_write(self):
        # not_found included: a look-alike that answers not_found to the saved key gets nothing.
        for result in ("mismatch", "device_mac_mismatch", "not_found"):
            with self.assertRaises(SystemExit):
                self.run_prove({"proof_key": b"k" * 32}, result)

    @staticmethod
    def mcuboot_image(body: bytes) -> bytes:
        import hashlib
        import struct
        hdr = struct.pack("<IIHHII", C.MCUBOOT_IMAGE_MAGIC, 0, 0x200, 0, len(body), 0)
        hdr += struct.pack("<BBHI", 0, 1, 1, 0) + b"\0" * 4
        hdr += b"\xff" * (0x200 - len(hdr))
        tlvs = struct.pack("<HH", 0x10, 32) + hashlib.sha256(hdr + body).digest()
        return hdr + body + struct.pack("<HH", C.MCUBOOT_TLV_INFO_MAGIC, 4 + len(tlvs)) + tlvs

    def run_dfu(self, body: bytes, **flags):
        """dfu's check of the image before it connects: 'connects', or the SystemExit that stops it."""
        import types

        args = types.SimpleNamespace(image="zephyr.signed.bin", unproven=False, address=None, allow_token_image=False)
        for k, v in flags.items():
            setattr(args, k, v)
        C.dfu_image_check(args, self.mcuboot_image(body))
        return "connects"

    def test_real_tokens_need_an_address(self):
        """setup and reprovision send --tokens only to the gadget --address names, checked before any scan."""
        import types

        with self.assertRaisesRegex(SystemExit, "--tokens needs --address"):
            C.tokens_need_address(types.SimpleNamespace(tokens="-", address=None))
        try:
            import bleak  # noqa: F401
        except ImportError:
            self.skipTest("bleak isn't installed: the commands themselves aren't run")

        class Scans(Exception):
            pass

        async def find_setup(args):
            raise Scans()

        saved = C.find_setup
        C.find_setup = find_setup
        try:
            for cmd in (C.cmd_setup, C.cmd_reprovision):
                args = types.SimpleNamespace(tokens="-", address=None, name=None, scan_secs=0, confirm_serial=None)
                with self.assertRaisesRegex(SystemExit, "--tokens needs --address"):
                    asyncio.run(cmd(args))
                args.address = "AA:BB:CC:DD:EE:FF"
                with self.assertRaises(Scans):
                    asyncio.run(cmd(args))
                args.tokens, args.address = None, None   # generated bench tokens: any gadget
                with self.assertRaises(Scans):
                    asyncio.run(cmd(args))
        finally:
            C.find_setup = saved

    @staticmethod
    def fake_token() -> bytes:
        """A token of the real shape (as esp32 main/identity.c takes one), made here so none sits in the repo."""
        import base64
        return b"mgst_" + base64.urlsafe_b64encode(os.urandom(32)).rstrip(b"=")

    def test_dfu_token_check_matches_the_token_shape(self):
        # Every ESP32 image carries the firmware's own mgst_ strings (identity.c's check, a console hint): not tokens.
        # Near misses too: a last character that carries more than four bits, one character short.
        own = b"\0".join([b"mgst_", b"or send >sdk_token=mgst_... on the console)", b"mgst_" + b"x" * 43,
                          b"mgst_" + b"A" * 42])
        self.assertEqual(C.image_token_findings(b"\0" * 64 + own + b"\0" * 64), [])
        self.assertEqual(self.run_dfu(b"\0" * 64 + own + b"\0" * 64), "connects")
        token = self.fake_token()
        self.assertEqual(len(token), 48)
        self.assertEqual(C.image_token_findings(own + b"\0" + token + b"\0"), ["it holds an SDK token (mgst_...)"])
        with self.assertRaisesRegex(SystemExit, "--allow-token-image"):
            self.run_dfu(b"\0" * 64 + own + b"\0" + token + b"\0" * 64)

    def test_dfu_refuses_a_token_image_in_every_mode(self):
        token_body = b"\0" * 64 + self.fake_token() + b"\0" * 64
        with self.assertRaisesRegex(SystemExit, "--allow-token-image"):
            self.run_dfu(token_body)
        self.assertEqual(self.run_dfu(token_body, allow_token_image=True), "connects")
        self.assertEqual(self.run_dfu(b"\0" * 256), "connects")
        # --unproven never sends one, the flag or not.
        with self.assertRaisesRegex(SystemExit, "proven gadget"):
            self.run_dfu(token_body, unproven=True, address="AA:BB", allow_token_image=True)
        self.assertEqual(self.run_dfu(b"\0" * 256, unproven=True, address="AA:BB"), "connects")

    def test_dfu_refuses_a_filled_token_slot(self):
        marker = b"MG-SDK-TOKEN-SLOT-v1:"
        blank = marker + b"\0" * (128 - len(marker))
        self.assertEqual(self.run_dfu(b"\0" * 64 + blank + b"\0" * 64), "connects")
        # Not blank: something was written into the slot behind the marker (no mgst_ prefix to find).
        filled = marker + b"tok-" + b"y" * 40 + b"\0" * (128 - len(marker) - 44)
        with self.assertRaisesRegex(SystemExit, "token slot .* isn't blank"):
            self.run_dfu(b"\0" * 64 + filled + b"\0" * 64)
        self.assertEqual(self.run_dfu(b"\0" * 64 + filled + b"\0" * 64, allow_token_image=True), "connects")
        # Only an MCUboot image's payload is read for the slot: other bytes are an unknown format.
        self.assertEqual(C.image_token_findings(b"\0" * 64 + filled), [])

    def test_unproven_needs_an_address_and_a_token_free_image(self):
        def check(data, address):
            C.unproven_dfu_check(type("A", (), {"address": address})(), data)
        with self.assertRaises(SystemExit):
            check(b"image", None)
        with self.assertRaises(SystemExit):
            check(b"image ... " + self.fake_token(), "AA:BB")
        check(b"image", "AA:BB")
        check(b"image ... mgst_0123", "AA:BB")   # the prefix alone isn't a token

    def test_dfu_does_not_reset_after_a_failed_slot_check(self):
        """dfu --test --reset: an image that isn't in the second slot afterwards is neither marked nor reset into."""
        import types

        sent = []

        class ResetWrite:
            pass

        mod = types.ModuleType("smpclient.requests.os_management")
        mod.ResetWrite = ResetWrite
        names = ("smpclient", "smpclient.requests", "smpclient.requests.os_management")
        saved_mods = {n: sys.modules.get(n) for n in names}
        for n in names[:2]:
            if saved_mods[n] is None:
                sys.modules[n] = types.ModuleType(n)
        sys.modules[names[2]] = mod

        class Client:
            _transport = types.SimpleNamespace(mtu=247, max_unencoded_size=240)

            async def connect(self, timeout):
                pass

            async def request(self, req):
                sent.append(req)
                return types.SimpleNamespace(rc=0)

            async def disconnect(self):
                pass

        async def pick(args):
            return "AA:BB", None

        async def smp_client(args, addr):
            return Client()

        async def none(*a, **k):
            return None

        async def listing(client):
            return []   # nothing in slot 1: the check fails

        async def upload(client, data, window, progress):
            return 1

        async def pressed(client, req, what):
            sent.append(req)
            return types.SimpleNamespace(rc=0)

        patch = {"pick": pick, "smp_client": smp_client, "smp_prove": none, "smp_params": none, "smp_list": listing,
                 "smp_upload": upload, "smp_request_pressed": pressed}
        saved = {k: getattr(C, k) for k in patch}
        with tempfile.TemporaryDirectory() as d:
            img = Path(d) / "zephyr.signed.bin"
            img.write_bytes(SmpProvesFirst.mcuboot_image(b"\0" * 256))
            args = types.SimpleNamespace(image=str(img), test=True, confirm=False, unproven=False, address="AA:BB",
                                         allow_token_image=False, window=1, reset=True)
            try:
                for k, v in patch.items():
                    setattr(C, k, v)
                rc = asyncio.run(C.cmd_dfu(args))
            finally:
                for k, v in saved.items():
                    setattr(C, k, v)
                for n, m in saved_mods.items():
                    if m is None:
                        sys.modules.pop(n, None)
                    else:
                        sys.modules[n] = m
        self.assertEqual(rc, 1)
        self.assertEqual(sent, [], "a mark or a reset after the failed check")

    def test_dfu_waits_for_the_gadgets_press(self) -> None:
        """An update write answered rc 10 goes again on the same connection until the press admits it (rc 0); rc 11
        stops dfu with the message."""
        from types import SimpleNamespace as NS

        class FakeClient:
            def __init__(self, rcs):
                self.rcs, self.sent = list(rcs), []

            async def request(self, req, timeout_s=None):
                self.sent.append(req)
                return NS(rc=self.rcs.pop(0), off=0)

        req = object()
        c = FakeClient([10, 10, 0])
        rsp = asyncio.run(C.smp_request_pressed(c, req, "upload", interval_s=0))
        self.assertEqual((rsp.rc, len(c.sent)), (0, 3))
        self.assertTrue(all(r is req for r in c.sent), "the same first write, unchanged")
        c = FakeClient([10, 11])
        with self.assertRaises(SystemExit) as e:
            asyncio.run(C.smp_request_pressed(c, req, "upload", interval_s=0))
        self.assertIn("not confirmed: no press in time or cancelled; run dfu again", str(e.exception))
        self.assertEqual(asyncio.run(C.smp_request_pressed(FakeClient([0]), req, "upload")).rc, 0)

    def upload(self, image: bytes, window: int, lose: int | None = None):
        """C.smp_upload through smpclient's SMPClient to a fake SMP server that behaves like Zephyr's img_mgmt:
        requests handled in order, each answered with the server's offset (where it still is after one out of
        order); request number `lose` is lost, with no answer. Returns the server, the progress offsets and the
        number of requests sent."""
        try:
            from smp import header as smphdr
            from smp import image_management as smpimg
            from smpclient import SMPClient
            from smpclient.transport import SMPTransport
        except ImportError:
            self.skipTest("smpclient isn't installed (tools/requirements-bench.txt)")

        class FakeServer(SMPTransport):
            def __init__(self):
                self.rx = bytearray()  # the image as written
                self.out: list[bytes] = []
                self.inflight = self.max_inflight = self.requests = self.biggest = 0
                self.initialize(2475)  # the server's MCUmgr buffer

            @property
            def mtu(self) -> int:
                return 244

            async def connect(self, address, timeout_s):
                pass

            async def disconnect(self):
                pass

            async def send(self, data: bytes) -> None:
                self.requests += 1
                self.biggest = max(self.biggest, len(data))
                self.inflight += 1
                self.max_inflight = max(self.max_inflight, self.inflight)
                if self.requests == lose:
                    self.inflight -= 1
                    return
                h = smphdr.Header.loads(data[:smphdr.Header.SIZE])
                req = smpimg.ImageUploadWriteRequest.loads(data)
                if req.off == len(self.rx):
                    self.rx += req.data
                self.out.append(smpimg.ImageUploadWriteResponse(sequence=h.sequence, off=len(self.rx)).BYTES)

            async def receive(self) -> bytes:
                while not self.out:
                    await asyncio.sleep(0)
                self.inflight -= 1
                return self.out.pop(0)

            async def send_and_receive(self, data: bytes) -> bytes:
                await self.send(data)
                return await self.receive()

        fake = FakeServer()
        offs: list[int] = []
        sent = asyncio.run(C.smp_upload(SMPClient(fake, "fake"), image, window, offs.append, timeout_s=1.0))
        return fake, offs, sent

    def test_dfu_upload_pipelines_up_to_its_window(self) -> None:
        """smp_upload writes the whole image, keeps up to its window of requests in flight and never more, and
        fills each request to the server's buffer, not one ATT write."""
        image = bytes(range(256)) * 400  # 100 KB
        for window in (1, 2, 3):
            with self.subTest(window=window):
                fake, offs, sent = self.upload(image, window)
                self.assertEqual(bytes(fake.rx), image)
                self.assertEqual(offs[-1], len(image))
                self.assertEqual(fake.max_inflight, window)
                self.assertLessEqual(fake.biggest, 2475)
                self.assertLess(sent, len(image) // 2000 + 3)

    def test_dfu_upload_resumes_after_a_lost_request(self) -> None:
        """A request lost in a pipelined upload: the next answer carries the server's offset, and smp_upload
        resumes from there to a complete image."""
        image = bytes(range(256)) * 400
        fake, offs, _ = self.upload(image, 2, lose=7)
        self.assertEqual(bytes(fake.rx), image)
        self.assertEqual(offs[-1], len(image))
        self.assertLessEqual(fake.max_inflight, 2)

    def test_queue_clear_needs_the_listed_queue(self):
        def status(clips, used):
            return bytes([C.P["mg_command_audio_queue"], C.P["mg_audio_queue_command_status"], 1]) \
                + used.to_bytes(4, "little") + (65536).to_bytes(4, "little") + clips.to_bytes(2, "little")
        self.assertTrue(C.queue_unchanged(status(2, 900), status(2, 900)))
        self.assertFalse(C.queue_unchanged(status(2, 900), status(3, 1400)), "a clip recorded since the listing")
        self.assertFalse(C.queue_unchanged(status(2, 900), status(2, 1000)))
        self.assertFalse(C.queue_unchanged(status(2, 900), b"\0" * 5))

    def test_queue_names_are_unique_per_batch(self):
        """A second batch (the gadget numbers its clips from 0 again) never overwrites the first's files."""
        with tempfile.TemporaryDirectory() as d:
            first = C.clip_path(d, "20261125-230000", 0)
            first.write_bytes(b"one")
            self.assertNotEqual(C.clip_path(d, "20261125-230500", 0), first, "the next batch reuses clip 0's name")
            again = C.clip_path(d, "20261125-230000", 0)
            self.assertNotEqual(again, first, "a batch in the same second overwrote clip 0")
            first.unlink()
            first.with_suffix(".lc3").write_bytes(b"one")
            self.assertNotEqual(C.clip_path(d, "20261125-230000", 0), first, "the clip's .lc3 overwritten")
            self.assertNotEqual(C.clip_path(d, "20261125-230000", 1), first)


if __name__ == "__main__":
    unittest.main()
