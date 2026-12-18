# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0

import json
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import unittest

from avatar_pixel import validate_pack
from avatar_pixel.tests.fixtures import avatar, encode

ROOT = Path(__file__).resolve().parent.parent
SDK = ROOT.parent


def environment():
    return {"PYTHONPATH": str(SDK), "PYTHONDONTWRITEBYTECODE": "1"}


class CLITests(unittest.TestCase):
    def run_cli(self, directory, *args, env=None):
        return subprocess.run(
            [sys.executable, "-B", "-m", "avatar_pixel", *args],
            cwd=directory,
            env=env or environment(),
            capture_output=True,
            timeout=15,
            check=False,
        )

    def test_cli_private_files_and_no_overwrite(self):
        with tempfile.TemporaryDirectory(prefix=".test-cli-", dir=ROOT) as scratch:
            directory = Path(scratch)
            source = directory / "synthetic.png"
            with avatar("robot") as image:
                source.write_bytes(encode(image))
            args = (
                "compile",
                "--input",
                str(source),
                "--output",
                "robot.mspix",
                "--preview",
                "robot.png",
                "--manifest",
                "robot.json",
                "--profile",
                "96",
                "--colors",
                "24",
                "--source-key",
                "ef" * 32,
            )
            result = self.run_cli(directory, *args)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout, b"compiled\n")
            self.assertEqual(result.stderr, b"")
            metadata = validate_pack((directory / "robot.mspix").read_bytes())
            self.assertEqual(metadata["width"], 96)
            self.assertEqual(metadata["source_key"], "ef" * 32)
            self.assertEqual(
                json.loads((directory / "robot.json").read_bytes())["source_key"],
                "ef" * 32,
            )
            for name in ("robot.mspix", "robot.png", "robot.json"):
                self.assertEqual(stat.S_IMODE((directory / name).stat().st_mode), 0o600)
            before = (directory / "robot.mspix").read_bytes()
            result = self.run_cli(directory, *args)
            self.assertEqual(result.returncode, 2)
            self.assertEqual((directory / "robot.mspix").read_bytes(), before)
            self.assertNotIn(str(source).encode(), result.stderr)

    def test_cli_rolls_back_only_its_new_files(self):
        with tempfile.TemporaryDirectory(prefix=".test-cli-", dir=ROOT) as scratch:
            directory = Path(scratch)
            with avatar("plant") as image:
                (directory / "source.png").write_bytes(encode(image))
            (directory / "existing.png").write_bytes(b"preserve existing work")
            result = self.run_cli(
                directory,
                "compile",
                "--input",
                "source.png",
                "--output",
                "new.mspix",
                "--preview",
                "existing.png",
            )
            self.assertEqual(result.returncode, 2)
            self.assertFalse((directory / "new.mspix").exists())
            self.assertEqual(
                (directory / "existing.png").read_bytes(), b"preserve existing work"
            )
            (directory / "linked.png").symlink_to(directory / "existing.png")
            result = self.run_cli(
                directory, "compile", "--input", "source.png", "--output", "linked.png"
            )
            self.assertEqual(result.returncode, 2)
            self.assertEqual(
                (directory / "existing.png").read_bytes(), b"preserve existing work"
            )

    def test_cli_no_device_fifo_or_urls(self):
        with tempfile.TemporaryDirectory(prefix=".test-cli-", dir=ROOT) as scratch:
            directory = Path(scratch)
            os.mkfifo(directory / "fifo")
            for path in ("fifo", "https://example.invalid/image.png"):
                result = self.run_cli(
                    directory, "compile", "--input", path, "--output", "never.mspix"
                )
                self.assertEqual(result.returncode, 2)
                self.assertNotIn(path.encode(), result.stderr)
                self.assertFalse((directory / "never.mspix").exists())

    def test_action_cli_writes_private_v2_pack_for_ordered_pngs(self):
        with tempfile.TemporaryDirectory(prefix=".test-actions-", dir=ROOT) as scratch:
            directory = Path(scratch)
            with avatar("robot") as image:
                (directory / "frame.png").write_bytes(encode(image))
            result = self.run_cli(
                directory,
                "compile-actions",
                "--action",
                "idle=frame.png",
                "--action",
                "idle=frame.png",
                "--action",
                "speaking=frame.png",
                "--output",
                "actions.mspix",
                "--preview",
                "idle-preview.png",
                "--manifest",
                "actions.json",
                "--profile",
                "32",
                "--frame-ms",
                "80",
                "--source-key",
                "ef" * 32,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout, b"compiled\n")
            metadata = validate_pack((directory / "actions.mspix").read_bytes())
            self.assertEqual(metadata["format"], "MSPIX02")
            self.assertEqual(metadata["source_key"], "ef" * 32)
            actions = {item["name"]: item for item in metadata["actions"]}
            self.assertEqual(actions["idle"]["durations_ms"], [80, 80])
            self.assertTrue(actions["idle"]["loop"])
            self.assertTrue(
                (directory / "idle-preview.png").read_bytes().startswith(b"\x89PNG")
            )
            for name in ("actions.mspix", "idle-preview.png", "actions.json"):
                self.assertEqual(stat.S_IMODE((directory / name).stat().st_mode), 0o600)

    def test_action_cli_stops_reading_past_the_combined_limit(self):
        # Five files just under 2 MiB pass 8 MiB together: reading stops there, so a
        # later argument (here a missing file) is never opened.
        with tempfile.TemporaryDirectory(prefix=".test-actions-", dir=ROOT) as scratch:
            directory = Path(scratch)
            (directory / "big.bin").write_bytes(b"\0" * (2 * 1024 * 1024 - 1))
            args = ["compile-actions"]
            for _ in range(5):
                args += ["--action", "idle=big.bin"]
            args += ["--action", "idle=missing.png", "--output", "actions.mspix"]
            result = self.run_cli(directory, *args)
            self.assertEqual(result.returncode, 2)
            self.assertEqual(result.stderr, b"animation_input_bytes_exceeded\n")
            self.assertFalse((directory / "actions.mspix").exists())


if __name__ == "__main__":
    unittest.main()
