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

"""test_ota.py: the AIT1 update path end to end on the host: the Muse apps'
update flows (the vendored conformance client, smplink.py: AndroidFlow and
IOSFlow as the shipped apps run them) against ait1_smp_server (the shared
core, unchanged, over the BK7258 engine on the host flash, with the
bootloader model at every reset), with real signed RBL packages; and the
signing key a build may use (package_ota.py key-header).

    AIT1_SMP_SERVER=... AIT1_PKGS=... python3 test_ota.py [-v]
    AIT1_REAL_BUILD=<build dir>   also updates with the build's own package
"""
import hashlib
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import unittest
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
sys.path.insert(0, str(ROOT.parent / "esp32/components/muse_gadget_ble/smp/conformance"))
sys.path.insert(0, str(ROOT / "tools"))
import package_ota as P  # noqa: E402
import smplink  # noqa: E402

SERVER = os.environ.get("AIT1_SMP_SERVER", str(ROOT / ".tmp/ota/ait1_smp_server"))
PKGS = Path(os.environ.get("AIT1_PKGS", str(ROOT / ".tmp/ota/pkgs")))
REAL = os.environ.get("AIT1_REAL_BUILD")
PK = P.load_pack()


def read(name):
    return (PKGS / name).read_bytes()


def smp(rbl, raw=None, version=None, build_id=None):
    """The .smp.bin: the envelope carries the image's own id unless a test says otherwise."""
    if raw is not None and (version is None or build_id is None):
        _, v, b = P.image_id(raw)
        version = version or v
        build_id = b if build_id is None else build_id
    return PK.pack(rbl, PK.parse_version(version), build_id)


class Server:
    def __init__(self, factory="factory.bin", region=None, auth=False):
        args = [SERVER, "--factory", str(PKGS / factory), "--boot-ms", "150", "--quiet"]
        if region:
            args += ["--bootloader-region", region]
        if auth:
            args += ["--auth", "unproven"]
        self.p = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        line = self.p.stdout.readline()
        assert line.startswith("PORT"), line
        self.port = int(line.split()[1])

    def link(self, mtu=247):
        lk = smplink.Link(self.port, mtu=mtu)
        assert lk.connect(10)
        return lk

    def stop(self):
        self.p.terminate()
        self.p.wait(5)
        self.p.stdout.close()


def drain(lk):
    """Responses that arrived for an earlier client (the reset's): a new Client starts at seq 0 again."""
    while not lk.responses.empty():
        lk.responses.get_nowait()


def fnv(b):
    h = 0x811C9DC5
    for x in b:
        h = ((h ^ x) * 0x01000193) & 0xFFFFFFFF
    return h


class Base(unittest.TestCase):
    def setUp(self):
        self.srv = Server()
        self.links = []

    def tearDown(self):
        for lk in self.links:
            lk.close()
        self.srv.stop()

    def link(self, mtu=247):
        lk = self.srv.link(mtu)
        self.links.append(lk)
        return lk

    def status(self, lk):
        return lk.status()

    def wait_idle(self, lk, t=3.0):
        end = time.time() + t
        while time.time() < end:
            s = lk.status()
            if s["held"] == 0:
                return s
            time.sleep(0.05)
        return lk.status()

    def assert_runs(self, lk, raw):
        s = lk.status()
        _, v, b = P.image_id(raw)
        self.assertEqual((s["version"], s["build_id"], s["app_fnv"], s["app_len"]), (v, b, fnv(raw), len(raw)), s)
        self.assertEqual((s["violations"], s["bad_programs"]), (0, 0), s)
        return s

    def reset_and_reconnect(self, lk):
        lk.disconnected.clear()
        smplink.Client(lk).reset()
        self.assertTrue(lk.disconnected.wait(10), "no disconnect after the reset")
        self.assertTrue(lk.connect(30), "no reconnect after the reset")
        drain(lk)


class Flows(Base):
    def update(self, flow_cls, mtu, rbl="big.rbl", raw="big.bin"):
        lk = self.link(mtu)
        image, img_raw = smp(read(rbl), read(raw)), read(raw)
        r = flow_cls(lk, image).run()
        self.assertTrue(r.ok, f"{flow_cls.__name__} MTU {mtu}: {r.failure} {r.log}")
        s = self.assert_runs(lk, img_raw)
        self.assertEqual(s["bl"], "installed")
        self.assertEqual(self.wait_idle(lk)["held"], 0)
        self.assertLessEqual(lk.max_notification, min(mtu - 3, 512))
        return r

    def test_android_mtu_23(self):
        self.update(smplink.AndroidFlow, 23)

    def test_android_mtu_517(self):
        self.update(smplink.AndroidFlow, 517)

    def test_ios_mtu_517(self):
        self.update(smplink.IOSFlow, 517)


class Resume(Base):
    def test_resume_after_link_drop(self):
        lk = self.link(185)
        image = smp(read("big.rbl"), read("big.bin"))
        try:
            smplink.AndroidFlow(lk, image, interrupt_at=len(image) // 2).run()
            self.fail("not interrupted")
        except InterruptedError:
            pass
        s = lk.status()
        self.assertEqual(s["phase"], 1)   # receiving
        lk.drop_link()
        self.assertTrue(lk.connect(5))
        r = smplink.AndroidFlow(lk, image).run()
        self.assertTrue(r.ok, r.failure)
        self.assertGreater(r.resumed_at or 0, 0, "the second run resumed")
        self.assert_runs(lk, read("big.bin"))

    def test_ios_resume_by_sha(self):
        lk = self.link(247)
        image = smp(read("big.rbl"), read("big.bin"))
        try:
            smplink.IOSFlow(lk, image, interrupt_at=len(image) // 3).run()
        except InterruptedError:
            pass
        lk.drop_link()
        self.assertTrue(lk.connect(5))
        r = smplink.IOSFlow(lk, image).run()
        self.assertTrue(r.ok, r.failure)
        self.assertGreater(r.resumed_at or 0, 0)

    def test_lost_fragment(self):
        lk = self.link(185)
        image = smp(read("new.rbl"), read("new.bin"))
        dropped = []

        def prog(off):
            if not dropped and off > len(image) // 3:
                lk.drop_next(1)
                dropped.append(off)
        r = smplink.AndroidFlow(lk, image, on_progress=prog).run()
        self.assertTrue(r.ok, r.failure)
        self.assertTrue(dropped)
        self.assert_runs(lk, read("new.bin"))


class Refusals(Base):
    def refuse(self, image, rc, mtu=185):
        lk = self.link(mtu)
        r = smplink.AndroidFlow(lk, image).run()
        self.assertFalse(r.ok)
        self.assertIn(f"error {rc}", r.failure or "", r.failure)
        s = self.wait_idle(lk)
        self.assertEqual((s["held"], s["claimed"], s["phase"]), (0, False, 0), s)
        self.reset_and_reconnect(lk)
        s = self.assert_runs(lk, read("factory.bin"))
        self.assertEqual(s["bl"], "nothing")

    def test_corrupt_envelope(self):
        image = bytearray(smp(read("new.rbl"), read("new.bin")))
        image[32 + 2000] ^= 1
        self.refuse(bytes(image), 9)

    def test_other_board_marker(self):
        self.refuse(smp(read("bad_marker.rbl"), read("new.bin")), 3)

    def test_too_big_for_the_app_region(self):
        self.refuse(PK.pack(read("bad_toobig.rbl"), (0, 1, 1, 0), 0x22222222), 2)

    def test_wrong_key(self):
        self.refuse(smp(read("bad_key.rbl"), read("new.bin")), 9)

    def test_signature(self):
        """Unsigned (refused at the header), signed with another key, a signature byte flipped: all rc 9, nothing
        installs."""
        for name in ("bad_unsigned.rbl", "bad_otherkey.rbl", "bad_sigflip.rbl"):
            with self.subTest(name=name):
                self.refuse(smp(read(name), read("new.bin")), 9)

    def test_vendor_takeover(self):
        lk = self.link(185)
        image = smp(read("big.rbl"), read("big.bin"))
        try:
            smplink.AndroidFlow(lk, image, interrupt_at=len(image) // 2).run()
        except InterruptedError:
            pass
        lk.vendor_takeover()
        time.sleep(0.1)
        s = self.wait_idle(lk)
        self.assertEqual((s["held"], s["claimed"]), (0, False), s)

    def test_no_memory(self):
        lk = self.link(185)
        c = smplink.Client(lk)
        lk.mem_fail(1)
        with self.assertRaises(smplink.SmpError) as e:
            c.image_state()
        self.assertEqual(e.exception.rc, 2)
        self.assertEqual(len(c.image_state()), 1)


class SigningKey(unittest.TestCase):
    """key-header, which tools/build.sh runs before anything is built: a build that isn't for development (no --dev-ok,
    CONFIG_MG_DEV_SIGNING_KEY off) refuses the public development key, a copy of it re-encoded under another name
    too, and a missing key; a development build takes it; a product's own key goes through either way."""

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="ait1-key-"))
        self.addCleanup(shutil.rmtree, self.tmp, ignore_errors=True)
        _, serialization, ec, _ = P._crypto()
        dev = P.load_key(P.DEV_KEY)
        self.copy = self.tmp / "copy.pem"
        self.copy.write_bytes(dev.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.TraditionalOpenSSL,
                                                serialization.NoEncryption()))
        self.own = self.tmp / "own.pem"
        self.own.write_bytes(ec.generate_private_key(ec.SECP256R1()).private_bytes(
            serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption()))

    def header(self, key, *dev_ok):
        out = self.tmp / "key.h"
        out.unlink(missing_ok=True)
        P.main(["key-header", "--key", str(key), *dev_ok, str(out)])
        return out.read_text()

    def test_product_build(self):
        for key in (P.DEV_KEY, self.copy, self.tmp / "missing.pem"):
            with self.subTest(key=key.name), self.assertRaises(SystemExit):
                self.header(key)
        self.assertIn("MG_BK_OTA_PUBKEY", self.header(self.own))

    def test_development_build(self):
        self.assertEqual(self.header(P.DEV_KEY, "--dev-ok"), self.header(self.copy, "--dev-ok"))
        self.assertIn("MG_BK_OTA_PUBKEY", self.header(self.own, "--dev-ok"))
        with self.assertRaises(SystemExit):
            self.header(self.tmp / "missing.pem", "--dev-ok")


class ReleaseGate(Base):
    """A release build: only a central that passed this connection's token proof changes the image (the server's
    --auth stands for mg_bk_smp.c's pf_may_change, the link's 0x09 frame for the proof). Refusals are rc 11 with
    nothing changed, reads stay open, and a link drop ends the proof: the resume waits for a new one."""

    def setUp(self):
        self.srv = Server(auth=True)
        self.links = []

    def test_only_a_proven_central_changes_the_image(self):
        lk = self.link(247)
        c = smplink.Client(lk)
        image, raw = smp(read("big.rbl"), read("big.bin")), read("big.bin")
        self.assertEqual(len(c.image_state()), 1)   # reads stay open
        sha = hashlib.sha256(image).digest()
        for name, body, group, cmd in (
            ("upload", {"off": 0, "len": len(image), "sha": sha, "data": image[:200]}, 1, 1),
            ("test", {"hash": smplink.image_hash(image), "confirm": False}, 1, 0),
            ("reset", {}, 0, 5),
            ("erase", {}, 1, 5),
        ):
            self.assertEqual(c.rc(c.request(2, group, cmd, body)), 11, name)
        time.sleep(0.3)
        s = lk.status()
        self.assertTrue(lk.connected.is_set(), "a refused reset dropped the link")
        self.assertEqual((s["held"], s["claimed"], s["phase"], s["boots"]), (0, False, 0, 1), s)

        lk.auth(True)
        with self.assertRaises(InterruptedError):
            smplink.AndroidFlow(lk, image, interrupt_at=len(image) // 2).run()
        lk.drop_link()
        self.assertTrue(lk.connect(5))   # a new connection, not proven
        r = smplink.AndroidFlow(lk, image).run()
        self.assertFalse(r.ok)
        self.assertIn("error 11", r.failure or "", r.failure)
        self.assertEqual(lk.status()["phase"], 1, "the held upload was dropped")
        lk.auth(True)
        r = smplink.AndroidFlow(lk, image).run()
        self.assertTrue(r.ok, r.failure)
        self.assertGreater(r.resumed_at or 0, 0, "the resume restarted from 0")
        self.assert_runs(lk, raw)

    def test_an_owner_change_ends_the_transfer(self):
        """A re-setup, Forget or unpair on the same connection (frame 0x0d): the transfer the former owner was
        allowed doesn't go on without a new proof, whether it was receiving (its next chunk), staged (its test mark),
        verifying for its test mark (nothing is marked) or committed (its reset); the link stays, and an image
        committed before the change still installs at the next proven reset."""
        lk = self.link(247)
        c = smplink.Client(lk)
        image, raw = smp(read("big.rbl"), read("big.bin")), read("big.bin")

        def owner_changed():
            lk.sock.sendto(b"\x0d", lk.addr)
            time.sleep(0.05)

        lk.auth(True)
        with self.assertRaises(InterruptedError) as cm:
            smplink.AndroidFlow(lk, image, interrupt_at=len(image) // 2).run()
        off = cm.exception.args[0]
        time.sleep(0.2)
        drain(lk)   # the interrupted flow's chunks still in flight
        owner_changed()
        self.assertEqual(c.rc(c.request(2, 1, 1, {"off": off, "data": image[off:off + 100]})), 11, "the next chunk")
        s = self.wait_idle(lk)
        self.assertEqual((s["held"], s["claimed"], s["phase"]), (0, False, 0), s)
        self.assertTrue(lk.connected.is_set())

        lk.auth(True)
        flow = smplink.AndroidFlow(lk, image)
        flow.upload(smplink.Result())
        s = lk.status()
        self.assertEqual((s["phase"], s["done"]), (1, s["total"]), s)   # all in: staged for its test mark
        owner_changed()
        test = {"hash": smplink.image_hash(image), "confirm": False}
        self.assertEqual(c.rc(c.request(2, 1, 0, test)), 11, "the test mark")
        s = self.wait_idle(lk)
        self.assertEqual((s["claimed"], s["phase"]), (False, 0), s)

        lk.auth(True)
        flow = smplink.AndroidFlow(lk, image)
        flow.upload(smplink.Result())
        c.send(2, 1, 0, test)   # its verify runs in steps after this request...
        owner_changed()         # ...and the owner changes meanwhile: the commit's writes are refused
        s = self.wait_idle(lk)
        self.assertEqual((s["claimed"], s["phase"]), (False, 0), s)
        lk.auth(True)
        self.reset_and_reconnect(lk)
        self.assert_runs(lk, read("factory.bin"))

        lk.auth(True)
        flow = smplink.AndroidFlow(lk, image)
        flow.upload(smplink.Result())
        flow.c.test(flow.hash)
        self.assertEqual(lk.status()["phase"], 4)   # committed
        owner_changed()
        self.assertEqual(c.rc(c.request(2, 0, 5, {})), 11, "the reset")
        time.sleep(0.3)
        self.assertTrue(lk.connected.is_set(), "a refused reset dropped the link")
        lk.auth(True)
        self.reset_and_reconnect(lk)
        self.assert_runs(lk, raw)


class State(Base):
    def test_image_state_overwrite_only(self):
        lk = self.link(247)
        image, raw = smp(read("big.rbl"), read("big.bin")), read("big.bin")
        h = smplink.image_hash(image)
        flow = smplink.AndroidFlow(lk, image)
        flow.upload(smplink.Result())
        staged = flow.c.image_state()
        s1 = next(s for s in staged if s["slot"] == 1)
        self.assertEqual((s1["hash"], s1.get("pending")), (h, None), staged)   # staged, not marked yet
        flow.c.test(h)
        slots = flow.c.image_state()
        s1 = next(s for s in slots if s["slot"] == 1)
        self.assertEqual((s1["hash"], s1.get("pending"), s1.get("permanent")), (h, True, True), slots)
        s0 = next(s for s in slots if s["slot"] == 0)
        self.assertTrue(s0["active"] and s0["confirmed"] and s0.get("permanent"))
        self.assertEqual(lk.status()["phase"], 4)   # committed
        # a new upload waits for the reset
        with self.assertRaises(smplink.SmpError) as e:
            smplink.AndroidFlow(lk, smp(read("new.rbl"), read("new.bin"))).upload(smplink.Result())
        self.assertEqual(e.exception.rc, 6)
        self.reset_and_reconnect(lk)
        slots = smplink.Client(lk).image_state()
        self.assertEqual(len(slots), 1, slots)
        s0 = slots[0]
        self.assertEqual((s0["hash"], s0["version"], s0.get("active"), s0.get("confirmed"), s0.get("permanent")),
                         (h, "0.2.0", True, True, True))
        smplink.Client(lk).confirm()   # a no-op without revert, answered 0
        self.assert_runs(lk, raw)

    def test_same_id_other_package(self):
        lk = self.link(247)
        r = smplink.AndroidFlow(lk, smp(read("big.rbl"), read("big.bin"))).run()
        self.assertTrue(r.ok, r.failure)
        # the same image packed again with another RBL timestamp: same id, another hash
        rbl = bytearray(read("big.rbl"))
        rbl[8] ^= 1
        rbl[92:96] = struct.pack("<I", zlib.crc32(bytes(rbl[:92])))
        r = smplink.AndroidFlow(lk, smp(bytes(rbl), read("big.bin"))).run()
        self.assertIn("error 6", r.failure or "")
        # the same file again: tested, reinstalled
        r = smplink.AndroidFlow(lk, smp(read("big.rbl"), read("big.bin"))).run()
        self.assertTrue(r.ok, r.failure)


class PowerCuts(Base):
    def cut_now(self, lk):
        lk.sock.sendto(b"\x0b", lk.addr)

    def cut_at(self, lk, n):
        lk.sock.sendto(b"\x0c" + struct.pack("<I", n), lk.addr)

    def test_cut_mid_upload(self):
        lk = self.link(247)
        image = smp(read("big.rbl"), read("big.bin"))
        try:
            smplink.AndroidFlow(lk, image, interrupt_at=len(image) // 2).run()
        except InterruptedError:
            pass
        lk.disconnected.clear()
        self.cut_now(lk)
        self.assertTrue(lk.disconnected.wait(5))
        self.assertTrue(lk.connect(10))
        s = self.assert_runs(lk, read("factory.bin"))
        self.assertEqual((s["bl"], s["boots"]), ("nothing", 2))
        r = smplink.AndroidFlow(lk, image).run()
        self.assertTrue(r.ok, r.failure)
        self.assert_runs(lk, read("big.bin"))

    def test_cut_at_every_commit_write(self):
        """The test write after a first update: the record (erase, write, magic last) and the package's first
        sector (write, magic last). Before the magic lands the first image runs and reads as itself; after, the
        new one runs and reads as itself."""
        first, first_raw = smp(read("big.rbl"), read("big.bin")), read("big.bin")
        image, raw = smp(read("new.rbl"), read("new.bin")), read("new.bin")
        h, h_first = smplink.image_hash(image), smplink.image_hash(first)
        outcomes = []
        for k in range(8):
            srv = Server()
            lk = srv.link(247)
            try:
                r = smplink.AndroidFlow(lk, first).run()
                self.assertTrue(r.ok, r.failure)
                flow = smplink.AndroidFlow(lk, image)
                flow.upload(smplink.Result())
                ops = lk.status()["flash_ops"]
                self.cut_at(lk, k)
                time.sleep(0.05)
                lk.disconnected.clear()
                try:
                    flow.c.request(2, 1, 0, {"hash": h, "confirm": False}, timeout=3)
                    tested = True
                except smplink.SmpError:
                    tested = False
                if tested:   # the cut comes after the commit's writes: the reset installs it
                    smplink.Client(lk).reset()
                self.assertTrue(lk.disconnected.wait(10))
                self.assertTrue(lk.connect(10))
                drain(lk)
                s = lk.status()
                new = s["build_id"] == 0x22222222
                self.assertEqual((s["violations"], s["bad_programs"]), (0, 0))
                active = smplink.Client(lk).image_state()[0]
                if new:
                    self.assertEqual(s["app_fnv"], fnv(raw))
                    self.assertEqual(active["hash"], h, f"cut {k}: the new image must read as itself")
                else:
                    self.assertEqual(s["app_fnv"], fnv(first_raw))
                    # itself, or (the record's write torn) the core's synthetic hash: never the new one
                    self.assertTrue(active["hash"] == h_first or active["hash"].startswith(b"mgsmp"),
                                    f"cut {k}: the first image read as {active['hash']!r}")
                outcomes.append((k, tested, "new" if new else "first" if active["hash"] == h_first else "first*"))
            finally:
                lk.close()
                srv.stop()
        self.assertTrue(all(o[2].startswith("first") for o in outcomes if not o[1]), outcomes)
        self.assertTrue(all(o[2] == "new" for o in outcomes if o[1]), outcomes)
        self.assertEqual(sum(not o[1] for o in outcomes), 5, outcomes)   # erase + 2 record writes + 2 commit writes
        print("\n  commit cuts (first* = record lost, synthetic hash):", outcomes, file=sys.stderr)


@unittest.skipUnless(REAL, "AIT1_REAL_BUILD not set")
class RealPackage(Base):
    def setUp(self):
        build = Path(REAL)
        self.raw = (build / "package/tmp/app_pack.bin").read_bytes()
        tmp = Path(tempfile.mkdtemp(prefix="ait1-real-"))
        self.addCleanup(shutil.rmtree, tmp, ignore_errors=True)
        out = tmp / "ait1-real.smp.bin"
        P.package(build, out)
        self.image = out.read_bytes()
        region = tmp / "ait1-bl-region.bin"
        region.write_bytes((build / "package/all-app.bin").read_bytes()[:0x11000])
        self.srv = Server(factory="big.bin", region=str(region))
        self.links = []

    def test_update_with_the_builds_package(self):
        lk = self.link(247)
        t = time.time()
        r = smplink.AndroidFlow(lk, self.image).run()
        self.assertTrue(r.ok, f"{r.failure} {r.log}")
        s = self.assert_runs(lk, self.raw)
        print(f"\n  real package: {len(self.image)} B uploaded and installed in {time.time() - t:.1f} s on the host, "
              f"running {s['version']} build {s['build_id']:08x}", file=sys.stderr)


if __name__ == "__main__":
    unittest.main()
