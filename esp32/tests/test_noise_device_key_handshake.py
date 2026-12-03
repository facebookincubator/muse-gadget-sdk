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

"""The device-key handshake on the host.

Builds tests/noise_device_key_handshake_harness.cpp with the production
noise_device_key_auth component, noise_core, the WebSocket framing extracted
from main/noise_control.cpp and a host PSA Crypto (see host_crypto.py), with
scripted attestation verifiers, then replays
tests/vectors/device_handshake_transcript_v1.json and the negative cases.
"""

from __future__ import annotations

import concurrent.futures
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import host_crypto  # noqa: E402


ROOT = Path(__file__).resolve().parents[1]
COMPONENTS = ROOT / "components"
CORE = COMPONENTS / "noise_core"
DEVICE_AUTH = COMPONENTS / "noise_device_key_auth"
VECTORS = ROOT / "tests" / "vectors"
CORE_SOURCES = (
    "ClientSession", "DeviceAuthInitiator", "InitiatorHandshake", "PrivateAuth",
    "PsaCryptoBackend", "ServiceCodec", "Status", "Transport", "TransportFrameCodec",
)
TRANSCRIPT_FIELDS = (
    "initiator_static_private_hex", "initiator_static_public_hex",
    "initiator_ephemeral_private_hex", "initiator_ephemeral_public_hex",
    "responder_static_private_hex", "responder_static_public_hex",
    "responder_ephemeral_private_hex", "device_key_hex", "key_id_hex",
    "client_nonce_hex", "vm_nonce_hex", "attestation_hex", "msg1_payload_hex",
    "msg1_wire_hex", "h1_hex", "device_vm_proof_hex", "msg2_payload_hex",
    "msg2_wire_hex", "msg2_ws_server_frame_header_hex", "h2_hex",
    "device_client_proof_hex", "msg3_payload_hex", "msg3_wire_hex",
    "final_handshake_hash_hex",
)
KAT_FIELDS = (
    "device_key_hex", "key_id_hex", "h1_hex", "h2_hex", "client_nonce_hex",
    "vm_nonce_hex", "device_vm_proof_hex", "device_client_proof_hex",
    "msg1_payload_hex", "msg3_payload_hex",
)


def _vectors_header() -> str:
    transcript = json.loads((VECTORS / "device_handshake_transcript_v1.json").read_text())
    kat = json.loads((VECTORS / "device_key_known_answer.json").read_text())
    if transcript["noise_protocol"] != "Noise_XX_25519_AESGCM_SHA256" or transcript["prologue_hex"]:
        raise AssertionError("unexpected transcript protocol or prologue")

    def struct(name: str, fields: tuple[str, ...], cases: list[dict], array: str) -> str:
        lines = [f"struct {name} {{", "    const char *name;"]
        lines += [f"    const char *{field};" for field in fields]
        lines += ["};", f"static const {name} {array}[] = {{"]
        for case in cases:
            values = [json.dumps(case["name"])] + [json.dumps(case[f]) for f in fields]
            lines.append("    {" + ", ".join(values) + "},")
        lines.append("};")
        return "\n".join(lines)

    return "\n".join([
        "#pragma once",
        struct("TranscriptVector", TRANSCRIPT_FIELDS, transcript["cases"], "kTranscriptCases"),
        struct("KnownAnswerVector", KAT_FIELDS, kat["cases"], "kKnownAnswerCases"),
        "",
    ])


def _extract(source: str, start: str, end: str) -> str:
    i = source.index(start)
    return source[i:source.index(end, i)]


def _firmware_websocket_includes(out: Path) -> None:
    source = (ROOT / "main" / "noise_control.cpp").read_text()
    (out / "noise_ws_io.inc").write_text(_extract(
        source, "static constexpr int64_t WS_FRAME_TIMEOUT_US", "static void make_uuid("))
    (out / "noise_ws_frames.inc").write_text(_extract(
        source, "// Send a masked binary WS frame.", "// ---- WebSocket upgrade"))
    (out / "noise_ws_handshake_io.inc").write_text(_extract(
        source, "struct ws_handshake_io {", "static bool trusted_wall_clock("))


class LinkDeviceHandshakeTest(unittest.TestCase):
    def test_transcript_replay_and_negative_cases(self) -> None:
        cxx = host_crypto.cxx_command()
        cc = host_crypto.cc_command()
        with tempfile.TemporaryDirectory() as tmpdir:
            tmp = Path(tmpdir)
            psa = host_crypto.psa_crypto_flags(cxx, tmp)
            (tmp / "device_handshake_vectors.h").write_text(_vectors_header())
            _firmware_websocket_includes(tmp)
            psa_compile, libs = host_crypto.split_flags(psa)
            includes = [
                "-I", str(tmp),
                "-I", str(ROOT / "main"),
                *psa_compile,
                "-I", str(CORE / "include"),
                "-I", str(DEVICE_AUTH / "include"),
                "-I", str(ROOT / "tests" / "link_fakes"),
            ]
            sanitize = host_crypto.sanitizer_flags(cxx, tmp)
            cxx_flags = ["-std=c++17", "-g", "-O1", "-fno-exceptions", "-fno-rtti",
                         "-DNOISE_BUILDING_TESTS=1", "-Wall", "-Wextra", *sanitize]
            jobs = []
            for name in CORE_SOURCES:
                jobs.append((cxx, cxx_flags, CORE / "src" / f"{name}.cpp"))
            strict = ["-Werror"]
            jobs.append((cc, ["-std=c11", "-g", "-O1", "-Wall", "-Wextra", *strict, *sanitize],
                         DEVICE_AUTH / "noise_device_key_auth.c"))
            jobs.append((cxx, [*cxx_flags, *strict], DEVICE_AUTH / "noise_device_key_handshake.cpp"))
            jobs.append((cxx, [*cxx_flags, *strict],
                         ROOT / "tests" / "noise_device_key_handshake_harness.cpp"))

            def compile_one(index_job):
                index, (compiler, flags, src) = index_job
                obj = tmp / f"{index:03d}_{src.stem}.o"
                proc = subprocess.run(
                    [*compiler, *flags, *includes, "-c", str(src), "-o", str(obj)],
                    text=True, capture_output=True,
                )
                return src, obj, proc

            objects = []
            workers = min(8, os.cpu_count() or 2)
            with concurrent.futures.ThreadPoolExecutor(workers) as pool:
                for src, obj, proc in pool.map(compile_one, enumerate(jobs)):
                    self.assertEqual(proc.returncode, 0, msg=f"{src}:\n{proc.stdout}{proc.stderr}")
                    objects.append(str(obj))
            binary = tmp / "noise_device_key_handshake_harness"
            linked = subprocess.run(
                [*cxx, *sanitize, *objects, *libs, "-o", str(binary)],
                text=True, capture_output=True,
            )
            self.assertEqual(linked.returncode, 0, msg=linked.stdout + linked.stderr)
            env = {**os.environ, "ASAN_OPTIONS": "detect_leaks=0:abort_on_error=1",
                   "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1"}
            ran = subprocess.run([str(binary)], text=True, capture_output=True, timeout=300,
                                 env=env)
            self.assertEqual(ran.returncode, 0, msg=ran.stdout + ran.stderr)
            self.assertIn("all checks passed", ran.stdout)


class AttestationCapabilityTest(unittest.TestCase):
    """Which builds can bind to a VM that must attest.

    Compiles noise_control.cpp's buffer sizing as written, for each board
    shape, with and without a verifier, and checks ATTESTATION_SUPPORTED: only
    PSRAM builds with a verifier hold the largest msg2 and can check it.
    """

    def test_only_builds_with_a_verifier_that_hold_the_largest_msg2_bind(self) -> None:
        source = (ROOT / "main" / "noise_control.cpp").read_text()
        sizing = _extract(source, "#if (CONFIG_MUSE_ENABLED && !CONFIG_SPIRAM && !CONFIG_HOMEHUB_TUNNEL)",
                          "static char s_node_id[64];")
        self.assertIn("static constexpr bool ATTESTATION_SUPPORTED =\n"
                      "    NOISE_DEVICE_KEY_ATTESTATION && WS_BUF_SIZE >= ATTESTED_MSG2_WIRE_MAX;",
                      sizing)
        shapes = {
            # (SPIRAM, MUSE, TUNNEL): supported
            (1, 0, 1): True,     # PSRAM control-only device with tunnel
            (1, 1, 0): True,     # Muse S3 boards
            (0, 0, 0): False,    # ideaspark bench board, 16 KiB
            (0, 1, 1): False,    # 16 KiB
            (0, 1, 0): False,    # Muse Waveshare C6, 7 KiB
        }
        cxx = host_crypto.cxx_command()
        with tempfile.TemporaryDirectory() as tmpdir:
            for ((spiram, muse, tunnel), fits), verifier in (
                    (item, verifier) for item in shapes.items() for verifier in (0, 1)):
                supported = fits and bool(verifier)
                with self.subTest(spiram=spiram, muse=muse, tunnel=tunnel, verifier=verifier):
                    src = Path(tmpdir) / f"attested_{spiram}{muse}{tunnel}{verifier}.cpp"
                    src.write_text(
                        f"#define NOISE_DEVICE_KEY_ATTESTATION {verifier}\n"
                        f"#define CONFIG_SPIRAM {spiram}\n"
                        f"#define CONFIG_MUSE_ENABLED {muse}\n"
                        f"#define CONFIG_HOMEHUB_TUNNEL {tunnel}\n"
                        "#include <cstddef>\n"
                        "#include <xplat/noise/core/ClientSession.h>\n"
                        "#include <xplat/noise/core/InitiatorHandshake.h>\n"
                        "#include \"noise_device_key_auth.h\"\n"
                        "using namespace musegadgets::noise::core;\n"
                        + sizing
                        + f"\nstatic_assert(ATTESTATION_SUPPORTED == {str(supported).lower()}, \"support\");\n"
                        "static_assert(!ATTESTATION_SUPPORTED || WS_BUF_SIZE >= 96 + 48 * 1024, \"msg2\");\n"
                    )
                    proc = subprocess.run(
                        [*cxx, "-std=c++17", "-fsyntax-only", "-I", str(CORE / "include"),
                         "-I", str(DEVICE_AUTH / "include"), str(src)],
                        text=True, capture_output=True,
                    )
                    self.assertEqual(proc.returncode, 0, msg=proc.stdout + proc.stderr)


if __name__ == "__main__":
    unittest.main()
