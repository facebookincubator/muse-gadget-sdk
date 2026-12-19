# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0

"""Exercise the host action converter and v2 install path with a fake board."""
import contextlib
import importlib.util
import io
import json
from pathlib import Path
import stat
import sys
import tempfile
import unittest

from PIL import Image

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT.parent))
sys.path.insert(0, str(ROOT / "tools/muse"))
from avatar_pixel import validate_pack  # noqa: E402
from avatar_pixel.tests.fixtures import encode  # noqa: E402

SCRIPT = ROOT / "tools/muse/pixel_avatar.py"
spec = importlib.util.spec_from_file_location("pixel_avatar_cli", SCRIPT)
pixel_avatar = importlib.util.module_from_spec(spec)
spec.loader.exec_module(pixel_avatar)


class FakeBoard:
    source_key = "ab" * 32
    commands = []

    def __init__(self, port):
        assert port == "fake-port"
        self.lines = []

    def __enter__(self):
        return self

    def __exit__(self, *_args):
        return False

    def status(self, timeout=5):
        return {"device": {"link": {"paired": True}}}

    def write_line(self, line):
        self.commands.append(line)
        if line == "pixel.assets":
            self.lines.append("@pixel_assets " + json.dumps({"source_key": self.source_key}))
        elif line.startswith("pixel.begin=") or line.startswith("pixel.chunk=") or line == "pixel.commit":
            self.lines.append("@pixel_install ok")
        elif line == "pixel":
            self.lines.append('@pixel {"status":"Installed"}')

    def read_line(self, _deadline):
        if not self.lines:
            return None
        return self.lines.pop(0)


class PixelAvatarCliTests(unittest.TestCase):
    def test_compile_and_install_v2_with_current_source_binding(self):
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp)
            image = Image.new("RGBA", (16, 16), (240, 20, 30, 255))
            (directory / "frame.png").write_bytes(encode(image))
            image.close()
            output = directory / "actions.mspix"
            preview = directory / "preview.png"
            FakeBoard.commands = []
            pixel_avatar.chat.Board = FakeBoard
            with contextlib.redirect_stdout(io.StringIO()):
                pixel_avatar.compile_action_sources(
                    "fake-port",
                    output,
                    preview,
                    [f"idle={directory / 'frame.png'}", f"idle={directory / 'frame.png'}",
                     f"speaking={directory / 'frame.png'}"],
                    32,
                    2,
                    False,
                    80,
                    [],
                    [],
                )
            metadata = validate_pack(output.read_bytes())
            self.assertEqual(metadata["format"], "MSPIX02")
            self.assertEqual(metadata["source_key"], FakeBoard.source_key)
            idle = next(item for item in metadata["actions"] if item["name"] == "idle")
            self.assertEqual(idle["durations_ms"], [80, 80])
            self.assertEqual(stat.S_IMODE(output.stat().st_mode), 0o600)

            with contextlib.redirect_stdout(io.StringIO()):
                pixel_avatar.install("fake-port", output, enable=False)
            self.assertEqual(FakeBoard.commands.count("pixel.assets"), 2)
            self.assertEqual(FakeBoard.commands[-1], "pixel")
            self.assertIn("pixel.commit", FakeBoard.commands)
            self.assertFalse(any(line == "pixel.on" for line in FakeBoard.commands))
            self.assertTrue(any(line.startswith("pixel.begin=") for line in FakeBoard.commands))


if __name__ == "__main__":
    unittest.main()
