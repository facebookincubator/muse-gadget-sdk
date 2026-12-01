# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0

import json
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import unittest

from avatar_pixel import compile_image
from avatar_pixel.tests.test_cli import environment
from avatar_pixel.tests.test_matte import outlined_white
from avatar_pixel.tests.fixtures import encode

ROOT = Path(__file__).resolve().parent.parent


class MatteInterfaceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        with outlined_white() as image:
            cls.encoded = encode(image)

    def test_cli_opt_in_and_default_private_files(self):
        with tempfile.TemporaryDirectory(
            prefix=".test-matte-cli-", dir=ROOT
        ) as scratch:
            directory = Path(scratch)
            (directory / "synthetic.png").write_bytes(self.encoded)
            args = [
                sys.executable,
                "-B",
                "-m",
                "avatar_pixel",
                "compile",
                "--input",
                "synthetic.png",
                "--output",
                "matted.mspix",
                "--manifest",
                "matted.json",
                "--remove-white-background",
            ]
            done = subprocess.run(
                args,
                cwd=scratch,
                env=environment(),
                capture_output=True,
                timeout=15,
                check=False,
            )
            self.assertEqual(done.returncode, 0, done.stderr)
            self.assertEqual(done.stdout, b"compiled\n")
            self.assertEqual(done.stderr, b"")
            pack = (directory / "matted.mspix").read_bytes()
            self.assertEqual(
                pack, compile_image(self.encoded, remove_white_background=True).pack
            )
            self.assertTrue(
                json.loads((directory / "matted.json").read_bytes())[
                    "white_background"
                ]["applied"]
            )
            self.assertEqual(
                stat.S_IMODE((directory / "matted.mspix").stat().st_mode), 0o600
            )
            done = subprocess.run(
                [
                    sys.executable,
                    "-B",
                    "-m",
                    "avatar_pixel",
                    "compile",
                    "--input",
                    "synthetic.png",
                    "--output",
                    "default.mspix",
                ],
                cwd=scratch,
                env=environment(),
                capture_output=True,
                timeout=15,
                check=False,
            )
            self.assertEqual(done.returncode, 0, done.stderr)
            self.assertEqual(
                (directory / "default.mspix").read_bytes(),
                compile_image(self.encoded).pack,
            )


if __name__ == "__main__":
    unittest.main()
