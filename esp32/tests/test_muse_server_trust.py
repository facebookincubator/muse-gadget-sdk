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

"""Muse's servers are pinned (components/muse_server_trust).

The pinned roots are exactly the list Meta's apps pin; the pinned check, run
against ESP-IDF's own Mbed TLS (server_trust_harness.c), takes the chains
Muse's servers serve and refuses others; and every connection that carries
Muse's credentials picks its check through the component.
"""

from __future__ import annotations

import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_crypto import cc_command, mbedtls_tls_flags  # noqa: E402
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
COMPONENT = ROOT / "components" / "muse_server_trust"
VECTORS = ROOT / "tests" / "vectors" / "server_trust"
sys.path.insert(0, str(COMPONENT))
import gen_pinned_roots  # noqa: E402

# SHA-256 of each whole root certificate, in pinned_roots.pem's order: the
# roots Meta's apps pin for its domains. Changing this list changes what every
# gadget flashed from now on trusts for its whole life
# (docs/server-certificates.md).
PINNED_ROOTS = [
    "52f0e1c4e58ec629291b60317f074671b85d7ea80d5b07273463534b32b40234",  # COMODO RSA
    "1793927a0614549789adce2f8f34f7f0b66d0f3ae3a3b84d21ec15dbba4fadc7",  # COMODO ECC
    "e793c9b02fd8aa13e21c31228accb08119643b749c898964b1746d46c3d4cbd2",  # USERTrust RSA
    "4ff460d54b9c86dabfbcfc5712e0400d2bed3fbc4d4fbdaa86e06adcd2a9ad7a",  # USERTrust ECC
    "4348a0e9444c78cb265e058d5e8944b4d84f9662bd26db257f8934a443c70161",  # DigiCert Global Root CA
    "cb3ccbb76031e5e0138f8dd39a23f9de47ffc35e43c1144cea27d46a5ab1cb5f",  # DigiCert Global Root G2
    "31ad6648f8104138c738f39ea4320133393e3a18cc02296ef97c2ac9ef6731d0",  # DigiCert Global Root G3
    "7431e5f4c3c1ce4690774f0b61e05440883ba9a01ed00ba6abd7806ed3b118cf",  # DigiCert High Assurance EV
    "552f7bdcf1a7af9e6ce672017f4f12abf77240c78e761ac203d1d9d20ac89988",  # DigiCert Trusted Root G4
    "371a00dc0533b3721a7eeb40e8419e70799d2b0a0f2c1d80693165f7cec4ad75",  # DigiCert TLS RSA4096 G5
    "018e13f0772532cf809bd1b17281867283fc48c6e13be9c69812854a490c1b05",  # DigiCert TLS ECC P384 G5
    "ebd41040e4bb3ec742c9e381d31ef2a41a48b6685c96e7cef3c1df6cd4331c99",  # GlobalSign Root CA
    "cbb522d7b7f127ad6a0113865bdf1cd4102e7d0759af635a7cf4720dc963c53b",  # GlobalSign Root CA - R3
    "2cabeafe37d06ca22aba7391c0033d25982952c453647349763a3ab5ad6ccf69",  # GlobalSign Root CA - R6
    "4fa3126d8d3a11d1c4855a4f807cbad6cf919d3a5a88b03bea2c6372d93c40c9",  # GlobalSign Root R46
    "96bcec06264976f37460779acf28c5a7cfe8a3c0aae11a8ffcee05c0bddf08c6",  # ISRG Root X1
    "69729b8e15a86efc177a57afb7171dfc64add28c2fca8cf1507e34453ccb1470",  # ISRG Root X2
]

# Every TLS connection that carries Muse's credentials.
MUSE_CONNECTIONS = {
    "main/noise_control.cpp": "muse_server_trust_for_host(tls_host)",
    "components/muse/muse_chat_session.cpp": "muse_server_trust_for_host(s_host)",
    "main/vm_api.c": "muse_server_trust_for_url(url)",
    "components/muse/muse_account_api.c": "muse_server_trust_for_url(FETCH_URL)",
    "components/network_proxy/network_proxy_tls.c": "muse_server_trust_for_host(host)",
}
# Downloads from a URL anyone may give (display.draw_url, Wi-Fi OTA) send no
# Muse credentials and keep the CA bundle; any other use of it is a new
# connection that must choose.
BUNDLE_USERS = {"main/image_fetch.c", "main/ota.c"}

_FORGE_CONFIG = """[req]
distinguished_name = dn
string_mask = default
prompt = no
[dn]
C = US
O = DigiCert Inc
OU = www.digicert.com
CN = DigiCert Global Root G2
[root]
basicConstraints = critical, CA:TRUE
keyUsage = critical, keyCertSign, cRLSign
[leaf]
subjectAltName = DNS:hatch.metaaivm.com
"""


def forge(directory: Path) -> tuple[Path, Path]:
    """A root with DigiCert Global Root G2's name and its own key, and a
    hatch.metaaivm.com leaf it signed."""
    openssl = shutil.which("openssl")
    if openssl is None:
        raise unittest.SkipTest("openssl is needed to forge a root")
    config = directory / "forge.cnf"
    config.write_text(_FORGE_CONFIG)
    root, leaf = directory / "forged_root.pem", directory / "forged_leaf.pem"
    for command in (
        [openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout",
         str(directory / "root.key"), "-out", str(root), "-days", "3650",
         "-config", str(config), "-extensions", "root"],
        [openssl, "req", "-newkey", "rsa:2048", "-nodes", "-keyout",
         str(directory / "leaf.key"), "-subj", "/CN=hatch.metaaivm.com",
         "-out", str(directory / "leaf.csr")],
        [openssl, "x509", "-req", "-in", str(directory / "leaf.csr"), "-CA", str(root),
         "-CAkey", str(directory / "root.key"), "-set_serial", "2", "-days", "365",
         "-extfile", str(config), "-extensions", "leaf", "-out", str(leaf)],
    ):
        done = subprocess.run(command, capture_output=True, text=True)
        if done.returncode != 0:
            raise AssertionError(" ".join(command) + "\n" + done.stderr)
    return leaf, root


class PinnedRootsTest(unittest.TestCase):
    def roots(self) -> list[bytes]:
        return gen_pinned_roots.read_roots((COMPONENT / "pinned_roots.pem").read_text())

    def test_exactly_the_pinned_list(self) -> None:
        self.assertEqual([hashlib.sha256(der).hexdigest() for der in self.roots()], PINNED_ROOTS)

    def test_each_comment_names_its_fingerprint(self) -> None:
        text = (COMPONENT / "pinned_roots.pem").read_text()
        self.assertEqual(re.findall(r"(?m)^# SHA-256: ([0-9a-f]{64})$", text), PINNED_ROOTS)

    def test_generated_table(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "muse_pinned_roots.c"
            done = subprocess.run(
                [sys.executable, str(COMPONENT / "gen_pinned_roots.py"),
                 str(COMPONENT / "pinned_roots.pem"), str(out)],
                capture_output=True, text=True)
            self.assertEqual(done.returncode, 0, done.stderr)
            text = out.read_text()
        self.assertIn(f"const size_t muse_pinned_root_count = {len(PINNED_ROOTS)};", text)
        for i, der in enumerate(self.roots()):
            offset, length = gen_pinned_roots.subject_span(der)
            self.assertIn(f"{{k_root_{i}, sizeof(k_root_{i}), {offset}, {length}}},", text)


class PinnedCheckTest(unittest.TestCase):
    """server_trust_harness.c against ESP-IDF's Mbed TLS."""

    def test_harness(self) -> None:
        cc = cc_command()
        compile_flags, link_flags = mbedtls_tls_flags()
        with tempfile.TemporaryDirectory(prefix="server-trust-") as tmp:
            tmp_path = Path(tmp)
            table = tmp_path / "muse_pinned_roots.c"
            subprocess.run([sys.executable, str(COMPONENT / "gen_pinned_roots.py"),
                            str(COMPONENT / "pinned_roots.pem"), str(table)], check=True)
            binary = tmp_path / "server_trust_harness"
            sanitizers = sanitizer_flags()
            built = subprocess.run(
                [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-g", "-O1", *sanitizers,
                 "-I", str(ROOT / "tests" / "server_trust_fakes"),
                 "-I", str(COMPONENT / "include"), "-I", str(COMPONENT),
                 *compile_flags,
                 str(ROOT / "tests" / "server_trust_harness.c"),
                 str(COMPONENT / "muse_server_trust.c"), str(table),
                 *link_flags, "-o", str(binary)],
                capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            leaf, root = forge(tmp_path)
            env = dict(os.environ, ASAN_OPTIONS="detect_leaks=1:abort_on_error=1",
                       UBSAN_OPTIONS="halt_on_error=1")
            ran = subprocess.run(
                [str(binary), str(VECTORS / "vm_host_chain.pem"),
                 str(VECTORS / "api_host_chain.pem"), str(VECTORS / "other_root_chain.pem"),
                 str(VECTORS / "other_root.pem"), str(leaf), str(root)],
                capture_output=True, text=True, env=env)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            self.assertEqual(ran.stdout.strip(), "ok")


class CallSitesTest(unittest.TestCase):
    def test_muse_connections_choose_their_check(self) -> None:
        for path, call in MUSE_CONNECTIONS.items():
            source = (ROOT / path).read_text()
            with self.subTest(path):
                self.assertIn(f"crt_bundle_attach = {call}", source)
                self.assertNotIn("esp_crt_bundle_attach", source)

    def test_nothing_else_reaches_for_the_bundle(self) -> None:
        users = set()
        for directory in ("main", "components"):
            for path in (ROOT / directory).rglob("*"):
                if path.suffix not in (".c", ".cpp", ".h") or "managed_components" in path.parts:
                    continue
                if "esp_crt_bundle_attach" in path.read_text(errors="replace"):
                    users.add(path.relative_to(ROOT).as_posix())
        self.assertEqual(users - {"components/muse_server_trust/muse_server_trust.c"}, BUNDLE_USERS)

    def test_no_check_is_skipped(self) -> None:
        for path in MUSE_CONNECTIONS:
            source = (ROOT / path).read_text()
            with self.subTest(path):
                for weakening in ("skip_common_name", "use_global_ca_store", "cacert_buf",
                                  "MBEDTLS_SSL_VERIFY_NONE", "MBEDTLS_SSL_VERIFY_OPTIONAL"):
                    self.assertNotIn(weakening, source)


if __name__ == "__main__":
    unittest.main()
