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
"""End-to-end for the Wi-Fi option (MGLS_ENABLE_WIFI): the phone against a sim
built with it (MGLS_SIM), started with --wifi MODE. The checks, statuses and
their order follow protocols/README.md (Gadget setup over Muse Link) and the
ESP32 Wi-Fi boards (esp32/main/ble_server.c provision_v2, app.c on_provision).
"""

import json
import os
import re
import sys
import unittest
from urllib.parse import unquote

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from phone import b64u, proof_key  # noqa: E402
from test_e2e import IOS_EXTRA, NODE, REPO, SDK, Base, Phone2, token  # noqa: E402

EXTRA = IOS_EXTRA
NET = {"ssid": "home net", "password": "pw 1234"}
KINDS = ("--wifi-auth", "open,owe,psk,sae")
ENDED = ("mgls: ended ({}: 0 the prompt dismissed, 1 no provision, 2 the Wi-Fi join never reported, 3 its end "
         "never went out)")
REASONS = ["", "not_found", "wrong_password", "unsupported_security", "no_ip", "timeout",
           "muse_unreachable"]


def nets(*aps) -> str:
    """The sim's scanresult argument for (name, rssi, secure) networks, the name as bytes or text."""
    return ";".join(f"{(n.encode() if isinstance(n, str) else n).hex()},{r},{int(sec)}" for n, r, sec in aps) or "-"


def fields(line: str) -> dict:
    """A sim "W join|k=v|.." or "C|k=v|.." line as a dict (the sim writes '%', '|' and control bytes as %XX)."""
    return {k: unquote(v) for k, v in (kv.split("=", 1) for kv in line.split("|")[1:])}


class WifiBase(Base):
    sim_args = ("--sdk", SDK, "--wifi", "optional") + KINDS

    def joins(self) -> list:
        return [fields(x) for x in self.sim.lines if x.startswith("W join|")]

    def commits(self) -> list:
        return [fields(x) for x in self.sim.lines if x.startswith("C|")]

    def scans(self) -> list:
        """The tokens wifi_scan() got, in order."""
        return [int(x.split("tok=")[1]) for x in self.sim.lines if x.startswith("W scan|")]

    def paired(self):
        p = self.phone()
        p.get_device_info()
        p.pair()
        return p

    def provision_wifi(self, p, access, refresh, net=None, extra=None):
        """provision_v2 with a network: its first status (wifi_connecting)."""
        obj = dict(NET if net is None else net)
        obj.update(EXTRA if extra is None else extra)
        return p.provision(access, refresh, obj)

    def joined(self, p, *reports):
        """The board reports; the statuses that went out."""
        for r in reports:
            self.sim.cmd("wifi " + r)
        p.poll()
        out = []
        while (m := p.recv()) is not None:
            out.append(p.open(m))
        return out


class DeviceInfo(WifiBase):
    def test_optional_lists_the_kinds(self):
        info = self.phone().get_device_info()
        self.assertEqual(info, {
            "type": "device_info", "node_id": NODE, "version": "1.0.0",
            "device_id": "hatch-link:02:00:00:00:00:01", "mac": "02:00:00:00:00:01",
            "model": "hatch_link", "pairing_protocol": 5, "pairing_auth": "none",
            "pairing_auth_epoch": 0, "pairing_policy": "confirm_press", "build_sha": "",
            "wifi": "optional", "mgcommands": 1, "wifi_auth": ["open", "owe", "psk", "sae"]})

    def test_no_kinds_no_list(self):
        # None, or only a bit of no kind the core knows: no list, and a named kind is ignored.
        for kinds in ((), ("--wifi-auth", "0x20")):
            with self.subTest(kinds=kinds):
                self.restart_sim("--sdk", SDK, "--wifi", "optional", "--no-mgcommands", *kinds)
                info = self.phone().get_device_info()
                self.assertEqual(info["wifi"], "optional")
                self.assertNotIn("wifi_auth", info)
                self.assertNotIn("mgcommands", info)
                p = self.paired()
                self.provision_wifi(p, token(600, 159), token(1300, 160), {"ssid": "home", "password": "pw",
                                                                          "auth": "sae"})
                self.assertEqual(self.joins()[-1]["auth"], "0")


class TokenOnly(WifiBase):
    def test_no_network_is_token_only_with_the_endpoints(self):
        self.restart_sim(*self.sim_args, "--wifi-ota")  # a board that would take ota_url with a network
        p = self.paired()
        a, r = token(600, 1), token(1300, 2)
        extra = dict(EXTRA, preferred_vm_id="vm-42", ota_url="https://x/fw.bin", ota_force=True)
        self.assertEqual(p.provision(a, r, extra)["status"], "auth_ok")
        self.assertEqual(self.joins(), [])
        c = self.commits()[-1]
        self.assertEqual((c["k"], c["flags"]), ("1", "7"))  # complete + Wi-Fi skipped + the derived id's
        self.assertEqual((c["ssid"], c["password"], c["ota_url"], c["ota_force"]), ("-", "-", "-", "0"))
        for key in ("username", "api_url", "api_url_v2", "noise_host"):
            self.assertEqual(c[key], EXTRA[key], key)
        self.assertEqual(c["vm"], "vm-42")
        d = self.sim.dump()
        self.assertEqual((d["access"], d["refresh"]), (a.encode(), r.encode()))
        self.assertEqual(self.sim.state()["wifi_skipped"], 1)
        self.assertEqual(p.proof(proof_key(a, NODE)), 1)

    def test_empty_ssid_and_password_are_token_only(self):
        p = self.paired()
        st = p.provision(token(600, 3), token(1300, 4), {"ssid": "", "password": "", "auth": "psk"})
        self.assertEqual(st["status"], "auth_ok")
        self.assertEqual(self.joins(), [])

    def test_not_a_network_is_missing_credentials(self):
        p = self.paired()
        for net in ({"ssid": "home"}, {"password": "pw"}, {"ssid": "", "password": "pw"},
                    {"ssid": "home", "password": None}, {"ssid": "home", "password": 5},
                    {"ssid": "n" * 33, "password": "pw"}, {"ssid": "\u00e9" * 17, "password": "pw"},
                    {"ssid": "home", "password": "p" * 65}):
            with self.subTest(net=net):
                st = p.provision(token(600, 5), token(1300, 6), net)
                self.assertEqual(st["status"], "error_missing_credentials")
        self.assertEqual(self.joins(), [])
        self.assertEqual(self.sim.state()["setup"], 0)
        # The longest name (32 bytes) and password (64) a network can have are taken.
        net = {"ssid": "n" * 32, "password": "p" * 64}
        self.assertEqual(self.provision_wifi(p, token(600, 93), token(1300, 94), net)["status"], "wifi_connecting")
        self.assertEqual((self.joins()[-1]["ssid"], self.joins()[-1]["password"]), (net["ssid"], net["password"]))
        self.assertEqual(self.joined(p, "failed")[0]["status"], "wifi_failed")
        self.assertEqual(p.provision(token(600, 7), token(1300, 8))["status"], "auth_ok")


class WifiStep(WifiBase):
    def test_join_then_commit(self):
        p = self.paired()
        a, r = token(600, 21), token(1300, 22)
        extra = dict(EXTRA, preferred_vm_id="vm-7")
        self.assertEqual(self.provision_wifi(p, a, r, extra=extra)["status"], "wifi_connecting")
        j = self.joins()
        self.assertEqual(len(j), 1)
        self.assertEqual((j[0]["ssid"], j[0]["password"], j[0]["auth"]), ("home net", "pw 1234", "0"))
        # The id flag the set will name (here the derived id's) comes with the join too.
        self.assertEqual((j[0]["k"], j[0]["flags"], j[0]["access"], j[0]["refresh"]), ("0", "5", "600", "1300"))
        self.assertEqual(j[0]["vm"], "vm-7")
        self.assertEqual(j[0]["api_url_v2"], EXTRA["api_url_v2"])
        self.assertEqual(self.sim.state()["setup"], 0, "nothing stored before the step ends")
        # A write meanwhile goes in front of the held message (850 B: within the room any provision_v2 leaves) and
        # leaves it as it was: the commit below has it all.
        rec = p.seal({"action": "wifi_scan", "pad": "x" * 510})
        self.assertLess(len(json.dumps(rec, separators=(",", ":"))), 890)
        p.write(rec)
        self.assertEqual(p.status()["status"], "error_operation_in_progress")
        self.assertEqual([m["status"] for m in self.joined(p, "connected")], ["wifi_connected"])
        self.assertEqual(self.joined(p, "connected"), [])  # reported again: wifi_connected goes out once
        self.assertEqual([m["status"] for m in self.joined(p, "ready")], ["auth_ok"])
        c = self.commits()[-1]
        self.assertEqual((c["k"], c["flags"], c["ssid"], c["password"]), ("1", "5", "home net", "pw 1234"))
        self.assertEqual((c["vm"], c["noise_host"]), ("vm-7", EXTRA["noise_host"]))
        d = self.sim.dump()
        self.assertEqual((d["access"], d["refresh"]), (a.encode(), r.encode()))
        s = self.sim.state()
        self.assertEqual((s["setup"], s["wifi_skipped"], s["active"]), (1, 0, 0))
        self.assertIn("provisioned", self.sim.events)
        self.assertEqual(p.proof(proof_key(a, NODE)), 1)
        # One provision per session, as token-only.
        self.assertEqual(p.provision(token(600, 23), token(1300, 24))["status"],
                         "error_pairing_confirm_required")

    def test_open_network_with_an_empty_password(self):
        p = self.paired()
        net = {"ssid": "cafe", "password": ""}
        self.assertEqual(self.provision_wifi(p, token(600, 25), token(1300, 26), net)["status"],
                         "wifi_connecting")
        self.assertEqual((self.joins()[-1]["ssid"], self.joins()[-1]["password"]), ("cafe", ""))
        self.assertEqual([m["status"] for m in self.joined(p, "connected", "ready")],
                         ["wifi_connected", "auth_ok"])
        self.assertEqual(self.commits()[-1]["password"], "")

    def test_join_that_reports_from_inside_the_call(self):
        p = self.paired()
        self.sim.cmd("joinsync connected,ready")
        self.assertEqual(self.provision_wifi(p, token(600, 29), token(1300, 30))["status"], "wifi_connecting")
        self.assertEqual([m["status"] for m in self.joined(p)], ["wifi_connected", "auth_ok"])

    def test_join_failure_then_another_network(self):
        p = self.paired()
        self.provision_wifi(p, token(600, 35), token(1300, 36))
        # A write while the step runs is answered busy and changes nothing, its record counter kept in step: a
        # rescan, a new hello (in plaintext); one still waiting when the step ends is taken first.
        p.write(p.seal({"action": "wifi_scan"}))
        self.assertEqual(p.status()["status"], "error_operation_in_progress")
        p.write(p.hello())
        self.assertEqual(p.recv(), "error_operation_in_progress")
        self.assertEqual(self.scans(), [])
        p.write(p.seal({"action": "nope"}), poll=False)
        self.assertEqual([m["status"] for m in self.joined(p, "failed")],
                         ["error_operation_in_progress", "wifi_failed"])
        other = {"ssid": "Home|5G", "password": "p|w%7c=\n"}  # any bytes but NUL reach the board as sent
        self.assertEqual(self.provision_wifi(p, token(600, 37), token(1300, 38), other)["status"], "wifi_connecting")
        self.assertEqual(len(self.joins()), 2)
        self.assertEqual([m["status"] for m in self.joined(p, "connected", "ready")],
                         ["wifi_connected", "auth_ok"])
        for got in (self.joins()[-1], self.commits()[-1]):
            self.assertEqual((got["ssid"], got["password"]), (other["ssid"], other["password"]))

    def test_every_failure_reason(self):
        p = self.paired()
        for i, name in enumerate(REASONS):
            with self.subTest(reason=name):
                self.provision_wifi(p, token(600, 39), token(1300, 40))
                if name == "muse_unreachable":
                    self.assertEqual(self.joined(p, "connected")[0]["status"], "wifi_connected")
                self.sim.cmd(f"wififail {i}")
                p.poll()
                want = {"type": "status", "status": "wifi_failed"}
                if name:
                    want["reason"] = name
                self.assertEqual(p.status(), want)
        self.assertEqual(self.sim.disconnects, 0)
        self.assertEqual(self.sim.state()["setup"], 0)
        self.assertEqual(p.provision(token(600, 41), token(1300, 42))["status"], "auth_ok")

    def test_the_tries_end_10_minutes_after_the_first_provision(self):
        # Each wifi_failed gives the next try 120 s, and each join 120 s, but no window runs past MGLS_WIFI_TRIES_MS
        # (10 min) after the session's first provision_v2: then the session ends as a timeout does, however many
        # tries. The last wifi_failed comes 50 s before the end; then the phone waits, or starts another join.
        for last in ("wifi_failed", "join"):
            with self.subTest(last=last):
                p = self.paired()
                self.provision_wifi(p, token(600, 157), token(1300, 158))
                end = p.t + 600_000
                for i in range(3):
                    p.poll(110_000)
                    self.assertEqual(self.joined(p, "failed")[0]["status"], "wifi_failed")
                    if i < 2 or last == "join":
                        p.poll(10_000 if i == 2 else 110_000)
                        self.assertEqual(self.provision_wifi(p, token(600, 157), token(1300, 158))["status"],
                                         "wifi_connecting")
                p.poll(end - p.t - 1_000)
                self.assertIsNone(p.recv())
                p.poll(2_000)
                self.assertEqual(p.status()["status"], "pairing_confirm_timeout")
                self.wait_disconnect(p, 100)
                self.assertEqual(self.commits(), [])

    def test_after_the_tries_end_only_a_report_already_in_goes_out(self):
        # A report already in at the end of the tries gets one more window, only for what it sends to go out, which
        # the stack holds back (MGLS_AGAIN) past the end: READY 10 s before it (wifi_connected, then a commit that
        # fails: error_storage), READY 2 s before it once wifi_connected went out (the failed commit's
        # error_storage), or a failure 2 s before it (wifi_failed, with its reason). A retry after the failed commit,
        # token-only or with a network, is refused as a timeout is (pairing_confirm_timeout and a drop): nothing
        # joined or committed. Once the wifi_failed has gone out the session ends at once: no rescan is taken.
        for report, retry in (("ready", {}), ("ready", NET), ("commit", {}), ("commit", NET), ("failed", None)):
            with self.subTest(report=report, network=bool(retry)):
                self.restart_sim(*self.sim_args)
                p = self.paired()
                self.provision_wifi(p, token(600, 161), token(1300, 162))
                end = p.t + 600_000
                while end - p.t > 120_000:  # each join fails 100 s in; the next comes 100 s later, the last 20 s
                    p.poll(100_000)        # before the end
                    self.assertEqual(self.joined(p, "failed")[0]["status"], "wifi_failed")
                    p.poll(min(100_000, end - p.t - 20_000))
                    self.assertEqual(self.provision_wifi(p, token(600, 161), token(1300, 162))["status"],
                                     "wifi_connecting")
                p.poll(end - p.t - (10_000 if report == "ready" else 2_000))
                if report == "commit":
                    self.assertEqual([m["status"] for m in self.joined(p, "connected")], ["wifi_connected"])
                if report != "failed":
                    self.sim.cmd("flashfail 5")
                self.sim.cmd("again 1000000")
                self.sim.cmd("wififail 1" if report == "failed" else "wifi ready")
                self.assertEqual(self.joined(p), [])
                self.sim.events.clear()
                p.poll(end - p.t + 30_000)
                self.assertNotIn("session_ended", self.sim.events)
                self.sim.cmd("again 0")
                got = self.joined(p)
                before = self.sim.disconnects
                if report == "failed":
                    self.assertEqual(got, [{"type": "status", "status": "wifi_failed", "reason": "not_found"},
                                           {"type": "status", "status": "pairing_confirm_timeout"}])
                    p.write(p.seal({"action": "wifi_scan"}))
                    self.assertIsNone(p.recv())
                    self.assertEqual(self.scans(), [])
                    p.poll(400)
                    self.assertEqual(self.sim.disconnects, before + 1)
                    self.assertEqual(self.commits(), [])
                    continue
                self.assertEqual([m["status"] for m in got],
                                 (["wifi_connected"] if report == "ready" else []) + ["error_storage"])
                joins = len(self.joins())
                p.write(p.seal(dict(retry, action="provision_v2", access_token=token(600, 163),
                                    refresh_token=token(1300, 164), token_type="device", **EXTRA)))
                p.poll()
                self.assertEqual(p.status()["status"], "pairing_confirm_timeout")
                self.assertIsNone(p.recv())
                self.wait_disconnect(p, 100)
                self.assertEqual((len(self.joins()), len(self.commits())), (joins, 1))  # only the one that failed
                self.assertEqual(self.sim.state()["setup"], 0)

    def test_join_that_never_reports_ends_with_status_and_drop(self):
        p = self.paired()
        self.assertEqual(self.provision_wifi(p, token(600, 45), token(1300, 46))["status"], "wifi_connecting")
        p.poll(119_000)
        self.assertIsNone(p.recv())
        p.poll(1_100)
        self.assertEqual(p.status()["status"], "pairing_confirm_timeout")
        self.assertIn(ENDED.format(2), self.sim.logs)
        self.assertIn("session_ended", self.sim.events)  # the board puts its saved networks back
        self.wait_disconnect(p, 100)
        self.sim.cmd("wifi ready")  # the join's late report changes nothing
        p.poll()
        self.assertEqual(self.sim.state()["setup"], 0)
        self.assertEqual(self.commits(), [])

    def test_a_write_that_cannot_be_taken_ends_the_step(self):
        # A write in before the step's end is taken first. One that doesn't fit beside the held provision_v2 (a
        # second provision_v2 as the apps send one, with the longest pair a session takes: 1,024 B and 919 B), or a
        # record that doesn't open (a bad tag), ends the session before a report that came in after it: READY
        # commits nothing (the set before stays), failed isn't answered.
        _, _, _, a1, _ = self.setup_device(extra=EXTRA)
        self.sim.cmd("disconnect")
        writes = (
            ("second_provision_v2", "error_invalid_command",
             lambda p: p.seal(dict(NET, action="provision_v2", access_token=token(1024, 120),
                                   refresh_token=token(919, 121), token_type="device", **EXTRA))),
            ("bad_tag", None, lambda p: dict(p.seal({"action": "wifi_scan"}), tag=b64u(bytes(16)))),
        )
        for name, answer, write in writes:
            for report in ("ready", "failed"):
                with self.subTest(write=name, report=report):
                    p = self.paired()
                    self.provision_wifi(p, token(600, 47), token(1300, 48))
                    self.sim.events.clear()
                    p.write(write(p), poll=False)
                    self.sim.cmd("wifi " + report)
                    p.poll()
                    if answer:
                        self.assertEqual(p.status()["status"], answer)
                    self.assertIsNone(p.recv())
                    self.assertIn("session_ended", self.sim.events)
                    self.wait_disconnect(p, 300)
                    self.assertEqual((len(self.commits()), self.sim.dump()["access"]), (1, a1.encode()))

    def test_a_report_in_time_is_not_lost_to_the_deadline(self):
        # Reported just before the deadline, polled at it: handled, also when wifi_connected finds no buffer at that
        # poll (MGLS_AGAIN) and goes out at the next.
        for again in (0, 1):
            with self.subTest(again=again):
                p = self.paired()
                a = token(600, 43 + again)
                self.provision_wifi(p, a, token(1300, 44))
                p.poll(119_990)
                self.sim.cmd("wifi ready")
                self.sim.cmd(f"again {again}")
                self.assertEqual([m["status"] for m in self.joined(p) + self.joined(p)], ["wifi_connected", "auth_ok"])
                self.assertEqual(self.sim.dump()["access"], a.encode())
        # A TX that never drains: the session ends one window (120 s) after the deadline, nothing committed, though
        # what the report sends has waited since 60 s before it.
        p = self.paired()
        self.provision_wifi(p, token(600, 141), token(1300, 142))
        deadline = p.t + 120_000
        p.poll(60_000)
        self.sim.cmd("wifi ready")
        self.sim.cmd("again 1000000")
        self.sim.events.clear()
        before = self.sim.disconnects
        p.poll(10)
        p.poll(deadline - p.t)
        p.poll(119_990)
        self.assertNotIn("session_ended", self.sim.events)
        p.poll(20)
        self.assertIn("session_ended", self.sim.events)
        self.assertIn(ENDED.format(3), self.sim.logs)
        p.poll()
        self.assertEqual(self.sim.disconnects, before + 1)
        self.sim.cmd("again 0")
        self.assertEqual(self.sim.dump()["access"], a.encode())

    def test_a_record_that_cannot_go_out_commits_nothing(self):
        # No buffer (MGLS_AGAIN) for the rest of this poll: wifi_connected goes out at the next, the commit after it.
        p = self.paired()
        a1 = token(600, 31)
        self.provision_wifi(p, a1, token(1300, 32))
        self.sim.cmd("again 2")
        self.assertEqual(self.joined(p, "connected", "ready"), [])
        self.assertEqual([m["status"] for m in self.joined(p)], ["wifi_connected", "auth_ok"])
        self.sim.cmd("disconnect")

        # A hard failure (notify() < 0) of a record a commit could follow spends a counter the phone never sees:
        # nothing goes out after it, the session ends and the link drops, and nothing is committed (the set before
        # stays), not by the join's READY nor by a token-only retry.
        def wifi_connecting(p):
            self.sim.cmd("notifyfail 1")
            p.write(p.seal(dict(NET, action="provision_v2", access_token=token(600, 101),
                                refresh_token=token(1300, 102), token_type="device", **EXTRA)))

        def busy_answer(p):
            self.provision_wifi(p, token(600, 103), token(1300, 104))
            self.sim.cmd("notifyfail 1")
            p.write(p.seal({"action": "wifi_scan"}))

        def wifi_connected(p):
            self.provision_wifi(p, token(600, 33), token(1300, 34))
            self.sim.cmd("notifyfail 1")
            self.joined(p, "connected")

        def wifi_failed(p):
            self.provision_wifi(p, token(600, 105), token(1300, 106))
            self.sim.cmd("notifyfail 1")
            self.joined(p, "failed")

        def scan_result(p):
            p.write(p.seal({"action": "wifi_scan"}))
            self.sim.cmd("notifyfail 1")
            self.sim.cmd("scanresult " + nets(("home net", -48, True)))

        for lose in (wifi_connecting, busy_answer, wifi_connected, wifi_failed, scan_result):
            with self.subTest(record=lose.__name__):
                p = self.paired()
                joins, before = len(self.joins()), self.sim.disconnects
                self.sim.events.clear()
                lose(p)
                self.sim.cmd("wifi connected")
                self.sim.cmd("wifi ready")
                p.write(p.seal({"action": "provision_v2", "access_token": token(600, 107),
                                "refresh_token": token(1300, 108), "token_type": "device"}))
                p.poll()
                self.assertIsNone(p.recv())
                self.assertEqual(self.sim.disconnects, before + 1)
                self.assertEqual((len(self.commits()), self.sim.dump()["access"]), (1, a1.encode()))
                self.assertIn("session_ended", self.sim.events)
                if lose is wifi_connecting:
                    self.assertEqual(len(self.joins()), joins, "no join behind it")

    def test_auth_failure_ends_the_session(self):
        self.sim.cmd("multiconn")
        p = self.paired()
        self.provision_wifi(p, token(600, 49), token(1300, 50))
        self.assertEqual([m["status"] for m in self.joined(p, "connected")], ["wifi_connected"])
        self.assertEqual([m["status"] for m in self.joined(p, "auth")], ["auth_failed"])
        self.assertIn("session_ended", self.sim.events)
        # Until the drop, 500 ms after auth_failed went out, nothing on the connection is taken and nothing moves
        # the drop: a token-only retry or another network (records under the old keys, each of which would put a
        # failed decryption's drop 300 ms out), a new hello; another connection is busy.
        t0, before = p.t, self.sim.disconnects
        for at, net in ((190, {}), (390, {"ssid": "other", "password": "x"})):
            p.poll(t0 + at - p.t)
            p.write(p.seal(dict(net, action="provision_v2", access_token=token(600, 63 + at),
                                refresh_token=token(1300, 63 + at), token_type="device")))
        p.write(p.hello())
        b = Phone2(self.sim, 247, t0=p.t)
        b.connect()
        b.write(b.hello(), poll=False)
        self.assertEqual(b.recv(), "error_operation_in_progress")
        p.poll(t0 + 495 - p.t)
        self.assertIsNone(p.recv())
        self.assertEqual(self.sim.disconnects, before)
        p.poll(10)
        self.assertEqual(self.sim.disconnects, before + 1)
        self.assertEqual((len(self.joins()), self.commits()), (1, []))
        self.assertEqual(self.sim.state()["setup"], 0)
        # An auth_failed that never finds a buffer (MGLS_AGAIN): dropped with the connection 120 s later, the
        # workspace back.
        p = self.paired()
        self.provision_wifi(p, token(600, 147), token(1300, 148))
        self.assertEqual([m["status"] for m in self.joined(p, "connected")], ["wifi_connected"])
        self.sim.cmd("again 1000000")
        self.assertEqual(self.joined(p, "auth"), [])
        before = self.sim.disconnects
        p.poll(119_990)
        self.assertEqual((self.sim.disconnects, self.sim.state()["ws"]), (before, 1))
        p.poll(20)
        self.assertEqual((self.sim.disconnects, self.sim.state()["ws"]), (before + 1, 0))
        self.sim.cmd("again 0")
        self.assertEqual(self.commits(), [])
        # mgls_abort() meanwhile (the firmware takes the workspace back, for media) cancels nothing: another
        # connection is still busy, and the drop comes when it would.
        p = self.paired()
        self.provision_wifi(p, token(600, 165), token(1300, 166))
        self.assertEqual([m["status"] for m in self.joined(p, "connected")], ["wifi_connected"])
        self.sim.cmd("again 1000000")
        self.assertEqual(self.joined(p, "auth"), [])
        t0, before = p.t, self.sim.disconnects
        self.sim.cmd("abort")
        self.sim.cmd("again 0")
        self.assertEqual(self.sim.state()["ws"], 0)
        b = Phone2(self.sim, 247, t0=p.t)
        b.connect()
        b.write(b.hello(), poll=False)
        self.assertEqual(b.recv(), "error_operation_in_progress")
        p.poll(t0 + 119_990 - p.t)
        self.assertEqual(self.sim.disconnects, before)
        p.poll(20)
        self.assertEqual(self.sim.disconnects, before + 1)
        self.assertEqual(self.commits(), [])

    def test_stale_progress_is_ignored(self):
        p = self.paired()
        self.provision_wifi(p, token(600, 51), token(1300, 52))
        self.assertEqual(self.joined(p, "failed")[0]["status"], "wifi_failed")
        self.assertEqual(self.joined(p, "ready"), [])  # a late report from that attempt
        old = self.joins()[-1]["tok"]
        self.provision_wifi(p, token(600, 53), token(1300, 54))
        self.assertNotEqual(self.joins()[-1]["tok"], old)
        self.sim.cmd(f"wifi ready {old}")  # the first step's token
        p.poll()
        self.assertIsNone(p.recv())
        self.assertEqual(self.sim.state()["setup"], 0)

    def test_disconnect_during_the_step_stores_nothing(self):
        p = self.paired()
        self.provision_wifi(p, token(600, 55), token(1300, 56))
        self.sim.cmd("disconnect")
        self.assertIn("session_ended", self.sim.events)
        self.sim.cmd("wifi ready")
        self.assertEqual(self.sim.state()["setup"], 0)
        self.assertEqual(self.sim.state()["ws"], 0, "workspace back (wiped) at the disconnect")

    def test_a_failed_commit_reported_at_the_deadline_gets_no_new_window(self):
        # READY reported just before the join's deadline and polled past it, its commit failing: error_storage goes
        # out, then the session ends as that deadline says (pairing_confirm_timeout and the drop); no retry is taken.
        # The one more window is only for an end whose message still waits for a buffer at the deadline, and the
        # deadline-first check of mgls_poll() (what a timed-out session holds back is cut before the pump) neither
        # takes it early nor gives one here.
        p = self.paired()
        self.provision_wifi(p, token(600, 165), token(1300, 166))
        deadline = p.t + 120_000
        self.assertEqual([m["status"] for m in self.joined(p, "connected")], ["wifi_connected"])
        p.poll(deadline - p.t - 10)
        self.sim.cmd("flashfail 5")
        self.sim.cmd("wifi ready")
        p.poll(20)
        got = []
        while (m := p.recv()) is not None:
            got.append(p.open(m)["status"])
        self.assertEqual(got, ["error_storage", "pairing_confirm_timeout"])
        self.wait_disconnect(p, 100)
        self.assertEqual(len(self.commits()), 1)  # only the one that failed
        self.assertEqual(self.sim.state()["setup"], 0)

    def test_wifi_connected_reported_at_the_deadline_goes_out_before_the_timeout(self):
        # The join reports it joined just before its deadline and nothing more; polled past it: wifi_connected goes
        # out, then the session ends as the deadline says (pairing_confirm_timeout and the drop). mgls_poll()'s
        # deadline-first check (what a timed-out session holds back is cut before the pump) doesn't lose a report
        # that came in time while nothing is held back.
        p = self.paired()
        self.provision_wifi(p, token(600, 167), token(1300, 168))
        deadline = p.t + 120_000
        p.poll(deadline - p.t - 10)
        self.sim.cmd("wifi connected")
        p.poll(20)
        got = []
        while (m := p.recv()) is not None:
            got.append(p.open(m)["status"])
        self.assertEqual(got, ["wifi_connected", "pairing_confirm_timeout"])
        self.wait_disconnect(p, 100)
        self.assertEqual(self.commits(), [])

    def test_a_message_held_back_at_the_steps_deadline_is_cut(self):
        # wifi_connecting held back (MGLS_AGAIN) until the join's deadline, a buffer freeing just before the poll that
        # sees it, with the join's connected report in by then: the session ends there with nothing more sent (the
        # phone rejects a record that skips a counter, so no timeout can follow the cut one) and the link drops.
        p = self.paired()
        self.sim.cmd("again 1000000")
        p.write(p.seal(dict(NET, action="provision_v2", access_token=token(600, 169), refresh_token=token(1300, 170),
                            token_type="device", **EXTRA)))
        deadline = p.t + 120_000
        self.assertEqual(len(self.joins()), 1)
        p.poll(deadline - p.t - 10)
        self.sim.events.clear()
        before = self.sim.disconnects
        self.sim.cmd("wifi connected")
        self.sim.cmd("again 0")
        p.poll(20)
        self.assertIsNone(p.recv())
        self.assertIn("session_ended", self.sim.events)
        self.assertEqual(self.sim.disconnects, before + 1)
        self.assertEqual(self.commits(), [])

    def test_a_hello_in_the_retry_window_runs_on_its_own_deadline(self):
        # After a wifi_failed the session waits for a retry (a new 120 s window). A hello then starts a session of
        # its own: the window goes with the old session, and the new one's confirm_required, held back by the stack
        # (MGLS_AGAIN), runs on its hello's 60 s: alive past the old window's end, then cut at its own deadline even
        # though a buffer frees just before the poll that sees it (never armed, the link drops).
        p = self.paired()
        self.provision_wifi(p, token(600, 171), token(1300, 172))
        self.assertEqual(self.joined(p, "failed")[0]["status"], "wifi_failed")
        window_end = p.t + 120_000
        p.poll(100_000)
        p.write(p.hello())
        p.accept_ready(p.recv())
        hello_deadline = p.t + 60_000
        self.sim.cmd("again 1000000")
        p.write(p.seal({"action": "pairing_client_finished"}))
        self.sim.events.clear()
        before = self.sim.disconnects
        p.poll(window_end - p.t + 5_000)
        self.assertNotIn("timeout", self.sim.events)
        self.assertEqual(self.sim.disconnects, before)
        p.poll(hello_deadline - p.t - 10)
        self.assertEqual(self.sim.disconnects, before)
        self.sim.cmd("again 0")
        p.poll(20)
        self.assertIsNone(p.recv())
        self.assertNotIn("confirm_armed", self.sim.events)
        self.assertIn("timeout", self.sim.events)
        self.assertEqual(self.sim.disconnects, before + 1)
        self.assertEqual(self.commits(), [])

    def test_commit_failure_after_join_keeps_the_old_set(self):
        _, _, _, a1, _ = self.setup_device(extra=EXTRA)
        self.sim.cmd("disconnect")
        p = self.paired()
        self.provision_wifi(p, token(600, 57), token(1300, 58))
        self.assertEqual([m["status"] for m in self.joined(p, "connected")], ["wifi_connected"])
        self.sim.cmd("flashfail 5")
        self.assertEqual([m["status"] for m in self.joined(p, "ready")], ["error_storage"])
        self.assertEqual(self.sim.dump()["access"], a1.encode())
        a2 = token(600, 59)  # a retry on the same session is taken (token-only here)
        self.assertEqual(p.provision(a2, token(1300, 60))["status"], "auth_ok")
        self.assertEqual(self.sim.dump()["access"], a2.encode())
        # An error_storage that can't go out (notify() < 0) spent a counter the phone never saw: the session ends
        # at once and the link drops, so no retry starts a step behind it. After the join, and before any step (a
        # token-only commit).
        def after_the_join(p):
            self.provision_wifi(p, token(600, 143), token(1300, 144))
            self.assertEqual([m["status"] for m in self.joined(p, "connected")], ["wifi_connected"])
            self.sim.cmd("flashfail 5")
            self.sim.cmd("notifyfail 1")
            self.assertEqual(self.joined(p, "ready"), [])

        def token_only(p):
            self.sim.cmd("flashfail 5")
            self.sim.cmd("notifyfail 1")
            p.write(p.seal({"action": "provision_v2", "access_token": token(600, 149),
                            "refresh_token": token(1300, 150), "token_type": "device"}))
            self.assertIsNone(p.recv())

        for lose in (after_the_join, token_only):
            with self.subTest(error_storage=lose.__name__):
                self.sim.cmd("disconnect")
                p = self.paired()
                self.sim.events.clear()
                before = self.sim.disconnects
                lose(p)
                joins = len(self.joins())
                p.write(p.seal(dict(NET, action="provision_v2", access_token=token(600, 145),
                                    refresh_token=token(1300, 146), token_type="device", **EXTRA)))
                self.assertIsNone(p.recv())
                self.assertEqual(len(self.joins()), joins)
                self.assertIn("session_ended", self.sim.events)
                self.assertEqual(self.sim.disconnects, before + 1)
                self.assertEqual(self.sim.dump()["access"], a2.encode())

    def test_set_up_again_with_a_network(self):
        self.restart_sim(*self.sim_args, "--wifi-ota")  # a board that takes ota_url on a first setup
        _, _, _, a1, _ = self.setup_device(extra=EXTRA)
        self.sim.cmd("disconnect")
        p = self.paired()
        a2 = token(600, 61)
        extra = dict(EXTRA, ota_url="https://x/fw.bin", ota_force=True)
        self.assertEqual(self.provision_wifi(p, a2, token(1300, 62), extra=extra)["status"], "wifi_connecting")
        self.assertEqual((self.joins()[-1]["ota_url"], self.joins()[-1]["ota_force"]), ("-", "0"))
        self.assertEqual(self.sim.logs.count("mgls: re-setup: ota_url ignored"), 1)
        self.assertEqual(self.sim.dump()["access"], a1.encode(), "the old set until the commit")
        self.assertEqual([m["status"] for m in self.joined(p, "connected", "ready")],
                         ["wifi_connected", "auth_ok"])
        self.assertEqual(self.commits()[-1]["ota_url"], "-")
        self.assertEqual(p.proof(proof_key(a2, NODE)), 1)
        self.assertEqual(p.proof(proof_key(a1, NODE)), 0)


class Auth(WifiBase):
    def test_a_named_kind_reaches_the_board(self):
        p = self.paired()
        for kind, n, pw in (("sae", 4, "pw"), ("psk", 3, "pw"), ("owe", 2, ""), ("open", 1, "")):
            with self.subTest(kind=kind):
                net = {"ssid": "home", "password": pw, "auth": kind}
                self.assertEqual(self.provision_wifi(p, token(600, 71), token(1300, 72), net)["status"],
                                 "wifi_connecting")
                self.assertEqual(self.joins()[-1]["auth"], str(n))
                self.assertEqual(self.joined(p, "failed")[0]["status"], "wifi_failed")
        self.provision_wifi(p, token(600, 73), token(1300, 74), {"ssid": "home", "password": "", "auth": None})
        self.assertEqual(self.joins()[-1]["auth"], "0")  # null names none

    def test_a_kind_that_does_not_fit_is_unsupported_security_without_a_join(self):
        p = self.paired()
        for net in ({"password": "", "auth": "psk"}, {"password": "", "auth": "sae"},
                    {"password": "pw", "auth": "open"}, {"password": "pw", "auth": "owe"},
                    {"password": "pw", "auth": "wep"}, {"password": "pw", "auth": 3}):
            with self.subTest(net=net):
                st = self.provision_wifi(p, token(600, 75), token(1300, 76), dict(net, ssid="home"))
                self.assertEqual(st["status"], "wifi_connecting")
                p.poll()
                self.assertEqual(p.status(), {"type": "status", "status": "wifi_failed",
                                              "reason": "unsupported_security"})
        self.assertEqual(self.joins(), [])
        self.assertEqual(p.provision(token(600, 77), token(1300, 78))["status"], "auth_ok")

    def test_a_kind_the_board_does_not_list(self):
        self.restart_sim("--sdk", SDK, "--wifi", "optional", "--wifi-auth", "open,psk")
        p = self.paired()
        self.provision_wifi(p, token(600, 79), token(1300, 80), {"ssid": "home", "password": "pw", "auth": "sae"})
        p.poll()
        self.assertEqual(p.status()["reason"], "unsupported_security")
        self.assertEqual(self.joins(), [])
        self.provision_wifi(p, token(600, 81), token(1300, 82), {"ssid": "home", "password": "pw", "auth": "psk"})
        self.assertEqual(self.joins()[-1]["auth"], "3")


class OtaUrl(WifiBase):
    """ota_url and ota_force reach only a board that installs over Wi-Fi (wifi_ota), ota_url only as https."""

    def test_only_https_and_only_to_a_board_that_takes_it(self):
        p = self.paired()
        self.provision_wifi(p, token(600, 13), token(1300, 14),
                            extra=dict(EXTRA, ota_url="https://x/fw.bin", ota_force=True))
        self.assertEqual((self.joins()[-1]["ota_url"], self.joins()[-1]["ota_force"]), ("-", "0"))
        self.assertEqual(self.joined(p, "failed")[0]["status"], "wifi_failed")
        self.restart_sim(*self.sim_args, "--wifi-ota")
        p = self.paired()
        longest = "https://x/" + "f" * 1013  # 1,023 bytes
        for url in ("http://x/fw.bin", "https://", "HTTPS://x/fw.bin", "ftp://x/fw.bin", "x/fw.bin",
                    "https://x/fw.bin\r\nX: y", "https://x/f\x01w.bin", "https://x/f w.bin",
                    "https://x/f\u00e9.bin", longest + "f"):
            with self.subTest(url=url):
                self.provision_wifi(p, token(100, 15), token(200, 16), extra=dict(EXTRA, ota_url=url, ota_force=True))
                self.assertEqual((self.joins()[-1]["ota_url"], self.joins()[-1]["ota_force"]), ("-", "0"))
                self.assertEqual(self.joined(p, "failed")[0]["status"], "wifi_failed")
        self.provision_wifi(p, token(100, 17), token(200, 18), extra=dict(EXTRA, ota_url=longest, ota_force=True))
        self.assertEqual((self.joins()[-1]["ota_url"], self.joins()[-1]["ota_force"]), (longest, "1"))
        self.assertEqual(self.joined(p, "failed")[0]["status"], "wifi_failed")
        self.provision_wifi(p, token(600, 17), token(1300, 18),
                            extra=dict(EXTRA, ota_url="https://x/fw.bin", ota_force=True))
        self.assertEqual((self.joins()[-1]["ota_url"], self.joins()[-1]["ota_force"]), ("https://x/fw.bin", "1"))
        self.assertEqual([m["status"] for m in self.joined(p, "connected", "ready")], ["wifi_connected", "auth_ok"])
        self.assertEqual((self.commits()[-1]["ota_url"], self.commits()[-1]["ota_force"]), ("https://x/fw.bin", "1"))


class PreferredVm(WifiBase):
    def test_only_a_vm_id_is_passed(self):
        p = self.paired()
        for vm, want in (("v" * 64, "v" * 64), ("v" * 65, "-"), ("has space", "-"), ("", "-"), (7, "-"),
                         ("caf\u00e9", "-")):
            with self.subTest(vm=vm):
                self.provision_wifi(p, token(600, 85), token(1300, 86), extra={"preferred_vm_id": vm})
                self.assertEqual(self.joins()[-1]["vm"], want)
                self.assertEqual(self.joined(p, "failed")[0]["status"], "wifi_failed")


class Hosts(WifiBase):
    """provision_v2's endpoints: only Muse's (esp32/components/muse/muse_server_hosts.h), before anything changes."""

    def test_an_endpoint_that_is_not_muses_is_refused(self):
        p = self.paired()
        for key, bad in (("api_url", "https://api.muse.ai.example"), ("api_url", "http://api.muse.ai"),
                         ("api_url_v2", "https://api.muse.ai/"), ("api_url_v2", "https://example.com"),
                         ("noise_host", "hatch.metaaivm.com:443"), ("noise_host", "example.com")):
            for net in ({}, NET):
                with self.subTest(key=key, value=bad, network=bool(net)):
                    st = p.provision(token(600, 95), token(1300, 96), dict(net, **dict(EXTRA, **{key: bad})))
                    self.assertEqual(st["status"], "error_invalid_host")
        self.assertEqual((self.joins(), self.commits()), ([], []))
        self.assertEqual(self.sim.state()["setup"], 0)
        # Muse's values (either API base in either field) and absent or empty ones (the defaults) pass.
        ok = {"api_url": "https://api.muse.ai", "api_url_v2": "https://hatch-api.meta.ai", "noise_host": ""}
        self.assertEqual(p.provision(token(600, 97), token(1300, 98), ok)["status"], "auth_ok")
        c = self.commits()[-1]
        self.assertEqual((c["api_url"], c["api_url_v2"], c["noise_host"]), (ok["api_url"], ok["api_url_v2"], "-"))

    def test_the_list_is_muse_server_hosts_h(self):
        with open(os.path.join(REPO, "esp32/components/muse/muse_server_hosts.h")) as f:
            hdr = f.read()
        with open(os.path.join(REPO, "xplat/mg_link_setup/src/mg_link_setup.c")) as f:
            core = f.read()

        def allowed(fn):
            return re.findall(r'"([^"]+)"', re.search(fn + r"\(.*?allowed\[\] = \{(.*?)\};", hdr, re.S).group(1))
        api, noise = allowed("muse_server_api_allowed"), allowed("muse_server_noise_allowed")
        self.assertTrue(api and noise)
        self.assertEqual(sorted(re.findall(r'strcmp\(v, "([^"]+)"\)', core)), sorted(api))
        self.assertEqual(re.findall(r'strcmp\(noise, "([^"]+)"\)', core), noise)
        # And the sim takes each, in either API field.
        p = self.paired()
        for a in api:
            for n in noise:
                with self.subTest(api=a, noise=n):
                    st = self.provision_wifi(p, token(600, 99), token(1300, 100),
                                             extra={"api_url": a, "api_url_v2": a, "noise_host": n})
                    self.assertEqual(st["status"], "wifi_connecting")
                    self.assertEqual(self.joined(p, "failed")[0]["status"], "wifi_failed")


class Scan(WifiBase):
    NETS = nets(("home net", -48, True), ("cafe", -80, False))

    def test_answered_from_inside_the_call(self):
        p = self.paired()
        self.sim.cmd("scansync " + self.NETS)
        p.write(p.seal({"action": "wifi_scan"}))
        self.assertIn("R scan 0", self.sim.lines)
        self.assertEqual(len(p.status()["networks"]), 2)
        # It answered, then returned nonzero: that answer alone, no empty list after it.
        self.sim.cmd("scansync " + self.NETS)
        self.sim.cmd("scanfail")
        p.write(p.seal({"action": "wifi_scan"}))
        self.assertEqual(len(p.status()["networks"]), 2)
        self.assertIsNone(p.recv())
        self.sim.cmd("scanfail")  # nonzero without an answer: an empty list
        p.write(p.seal({"action": "wifi_scan"}))
        self.assertEqual(p.status()["networks"], [])

    def test_busy_then_again(self):
        p = self.paired()
        p.write(p.seal({"action": "wifi_scan"}))
        self.sim.cmd("again 2")
        p.write(p.seal({"action": "nope"}))  # its answer finds no buffer: still going out
        self.assertIn("R scan 1", self.sim.cmd("scanresult " + self.NETS))  # MGLS_AGAIN: the scan stays live
        p.poll()
        self.assertEqual(p.status()["status"], "error_unknown_action")
        self.assertIn("R scan 0", self.sim.cmd("scanresult " + self.NETS))
        self.assertIn("R scan -1", self.sim.cmd("scanresult -"))  # one answer per scan
        p.poll()
        self.assertEqual(len(p.status()["networks"]), 2)
        self.assertIsNone(p.recv())

    def test_only_the_newest_scan_is_answered(self):
        p = self.paired()
        p.write(p.seal({"action": "wifi_scan"}))
        p.write(p.seal({"action": "wifi_scan"}))
        first, second = self.scans()
        self.assertNotEqual(first, second)
        self.sim.cmd(f"scantok {first}")
        self.assertIn("R scan -1", self.sim.cmd("scanresult " + self.NETS))
        self.sim.cmd(f"scantok {second}")
        self.assertIn("R scan 0", self.sim.cmd("scanresult " + self.NETS))
        self.assertEqual(len(p.status()["networks"]), 2)

    def test_scan_needs_a_confirmed_session(self):
        p = self.phone()
        p.pair(press=False)
        p.write(p.seal({"action": "wifi_scan"}))
        self.assertEqual(p.status()["status"], "error_pairing_confirm_required")
        self.assertEqual(self.scans(), [])

    def test_names_are_escaped_and_ones_that_cannot_come_back_left_out(self):
        p = self.paired()
        p.write(p.seal({"action": "wifi_scan"}))
        tricky = 'a"b\\c\x01d","rssi":0,"x":"'  # spliced in raw, it would add members
        aps = [(tricky, -50, True), ("caf\u00e9", -60, False), ("", -61, False), ("n" * 33, -62, True),
               (b"\xff\xfe", -63, True), (b"\xc0\xaf", -64, True), (b"\xed\xa0\x80", -65, True),
               (b"a\x00b", -66, True), (b"ab\xe2\x82", -67, True), ("n" * 32, 0, False)]
        self.assertIn("R scan 0", self.sim.cmd("scanresult " + nets(*aps)))
        self.assertEqual(p.status(), {"type": "wifi_scan_result", "networks": [
            {"ssid": tricky, "rssi": -50, "secure": True}, {"ssid": "caf\u00e9", "rssi": -60, "secure": False},
            {"ssid": "n" * 32, "rssi": 0, "secure": False}]})

    def test_a_long_list_sends_the_strongest_that_fit(self):
        p = self.paired()
        p.write(p.seal({"action": "wifi_scan"}))
        sent = [{"ssid": f"net {i:02} " + "n" * 23, "rssi": -40 - i, "secure": True} for i in range(40)]
        self.sim.cmd("scanresult " + nets(*(tuple(a.values()) for a in sent)))
        got = p.status()["networks"]
        self.assertEqual(got, sent[:len(got)])  # in the board's order

        def size(k):
            return len(json.dumps(sent[:k], separators=(",", ":")))
        self.assertLessEqual(size(len(got)), 640)  # MGLS_WIFI_SCAN_MAX
        self.assertGreater(size(len(got) + 1), 640)

    def test_late_result_after_the_session_moved_on_is_dropped(self):
        p = self.paired()
        p.write(p.seal({"action": "wifi_scan"}))
        self.assertEqual(p.provision(token(600, 87), token(1300, 88))["status"], "auth_ok")
        late = "scanresult " + nets(("x", -1, False))
        self.assertIn("R scan -1", self.sim.cmd(late))
        p.poll()
        self.assertIsNone(p.recv())
        # Nor does it reach the next confirmed session, which asked for no scan.
        self.sim.cmd("disconnect")
        p = self.paired()
        self.assertIn("R scan -1", self.sim.cmd(late))
        p.poll()
        self.assertIsNone(p.recv())


class NoneInAWifiBuild(WifiBase):
    """The option compiled in, wifi MGLS_WIFI_NONE: as without it (test_e2e.py runs whole against this build), the
    endpoints neither checked nor kept."""

    sim_args = ("--sdk", SDK, "--wifi", "none") + KINDS

    def test_as_without_the_option(self):
        p = self.phone()
        info = p.get_device_info()
        self.assertEqual(info["wifi"], "none")
        self.assertNotIn("wifi_auth", info)
        p.pair()
        st = p.provision(token(600, 89), token(1300, 90), {"ssid": "home", "password": "pw"})
        self.assertEqual(st["status"], "error_wifi_unsupported")
        p.write(p.seal({"action": "wifi_scan"}))
        self.assertEqual(p.status(), {"type": "wifi_scan_result", "networks": []})
        self.assertEqual(p.provision(token(600, 91), token(1300, 92), IOS_EXTRA)["status"], "auth_ok")
        c = self.commits()[-1]
        self.assertEqual((c["flags"], c["username"], c["api_url_v2"], c["vm"]), ("7", "-", "-", "-"))
        self.assertEqual((self.joins(), self.scans()), ([], []))


if __name__ == "__main__":
    unittest.main()
