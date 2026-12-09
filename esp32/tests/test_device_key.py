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

"""Runs the provision_v2 device key parser and base64 codec on the host.

tests/device_key_harness.c covers the all-or-none field rules and the
malformed inputs that must return error_invalid_device_key. This module also
checks the strict decoder against Python's base64 module over random keys and
single-character mutations of their encodings.
"""

from __future__ import annotations

import base64
import binascii
import os
import random
import shlex
import shutil
import subprocess
import tempfile
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_child import run_child  # noqa: E402
from host_sanitizers import sanitizer_flags  # noqa: E402


ROOT = Path(__file__).resolve().parents[1]
ALPHABET = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/="


def _cc_command() -> list[str]:
    cmd = shlex.split(os.environ.get("CC", "cc"))
    if not cmd or shutil.which(cmd[0]) is None:
        raise unittest.SkipTest("C compiler not available")
    return cmd


def _sanitizer_flags(cc: list[str], tmp: Path) -> list[str]:
    probe = tmp / "asan_probe"
    flags = sanitizer_flags()
    proc = subprocess.run(
        [*cc, "-x", "c", "-std=c11", *flags, "-o", str(probe), "-"],
        input=b"int main(void) { return 0; }\n",
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if proc.returncode != 0:
        return []
    run = subprocess.run([str(probe)], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    return flags if run.returncode == 0 else []


def _strict_decode(text: str, length: int) -> bytes | None:
    """The spec's rule: standard padded base64, exactly `length` bytes."""
    try:
        raw = base64.b64decode(text, validate=True)
    except (binascii.Error, ValueError):
        return None
    if len(raw) != length or base64.b64encode(raw).decode() != text:
        return None
    return raw


class DeviceKeyHarnessTest(unittest.TestCase):
    binary: Path
    _tmp: tempfile.TemporaryDirectory[str]

    @classmethod
    def setUpClass(cls) -> None:
        cc = _cc_command()
        cls._tmp = tempfile.TemporaryDirectory()
        tmp = Path(cls._tmp.name)
        cls.binary = tmp / "device_key_harness"
        compiled = subprocess.run(
            [
                *cc,
                "-std=c11",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-g",
                "-O1",
                *_sanitizer_flags(cc, tmp),
                "-I",
                str(ROOT / "tests" / "link_fakes"),
                "-I",
                str(ROOT / "main"),
                str(ROOT / "tests" / "device_key_harness.c"),
                str(ROOT / "main" / "device_key.c"),
                str(ROOT / "tests" / "link_fakes" / "cJSON.c"),
                "-o",
                str(cls.binary),
            ],
            cwd=ROOT,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        if compiled.returncode != 0:
            cls._tmp.cleanup()
            raise AssertionError(compiled.stdout + compiled.stderr)

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def _run(self, *args: str, stdin: str | None = None) -> str:
        # The driver's input through a file, never a pipe (host_child.py).
        ran = run_child(
            [str(self.binary), *args],
            cwd=ROOT,
            input=stdin,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env={**os.environ, "UBSAN_OPTIONS": "halt_on_error=1"},
        )
        self.assertEqual(ran.returncode, 0, msg=ran.stdout + ran.stderr)
        return ran.stdout

    def test_parser_and_codec_unit_cases(self) -> None:
        self.assertIn("PASS", self._run())

    def test_decoder_agrees_with_python_base64(self) -> None:
        rng = random.Random(0x5EED)
        cases: list[tuple[int, str]] = []
        for length in (16, 32):
            for _ in range(64):
                encoded = base64.b64encode(rng.randbytes(length)).decode()
                cases.append((length, encoded))
                cases.append((32 if length == 16 else 16, encoded))
                cases.append((length, encoded.rstrip("=")))
                cases.append((length, encoded.replace("+", "-").replace("/", "_")))
                pos = rng.randrange(len(encoded))
                mutated = encoded[:pos] + rng.choice(ALPHABET) + encoded[pos + 1 :]
                cases.append((length, mutated))
                cases.append((length, encoded[:-1]))
                cases.append((length, encoded + "A"))

        out = self._run(
            "--b64", stdin="".join(f"{length} {text}\n" for length, text in cases)
        ).splitlines()
        self.assertEqual(len(out), len(cases))
        accepted = 0
        for (length, text), got in zip(cases, out):
            want = _strict_decode(text, length)
            expected = want.hex() if want is not None else "invalid"
            self.assertEqual(got, expected, msg=f"length={length} input={text!r}")
            accepted += want is not None
        # Every random key's own encoding must round-trip.
        self.assertGreaterEqual(accepted, 128)


if __name__ == "__main__":
    unittest.main()
