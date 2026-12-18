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

"""sound.play: main/sound_play.c against a fake daemon, session, decoder and voice task
(tests/link_sound_play_harness.c)."""

from __future__ import annotations

import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_child import run_child  # noqa: E402 (macOS's pipe deadlock on a driver's input: host_child.py)
from host_cjson import cjson_dir, cjson_source  # noqa: E402
from host_sanitizers import sanitizer_flags  # noqa: E402


ROOT = Path(__file__).resolve().parents[1]
TESTS = ROOT / "tests"


def _cc_command() -> list[str]:
    cmd = shlex.split(os.environ.get("CC", "cc"))
    if not cmd or shutil.which(cmd[0]) is None:
        raise unittest.SkipTest("C compiler not available")
    return cmd


def _sanitizer_flags(cc: list[str], tmp: Path) -> list[str]:
    probe = tmp / "asan_probe"
    flags = sanitizer_flags()
    proc = run_child([*cc, "-x", "c", "-std=c11", *flags, "-o", str(probe), "-"],
                     input=b"int main(void) { return 0; }\n", stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if proc.returncode != 0:
        return []
    run = subprocess.run([str(probe)], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                         env={**os.environ, "ASAN_OPTIONS": "abort_on_error=1"})
    return flags if run.returncode == 0 else []


class LinkSoundPlayTest(unittest.TestCase):
    def test_download_session_fencing_and_results(self) -> None:
        cc = _cc_command()
        with tempfile.TemporaryDirectory() as tmpdir:
            tmp = Path(tmpdir)
            binary = tmp / "link_sound_play_harness"
            wrapped = tmp / "sound_play.c"
            wrapped.write_text('#include "sound_play_alloc.h"\n'
                               f'#include "{ROOT / "main" / "sound_play.c"}"\n')
            sanitizers = _sanitizer_flags(cc, tmp)
            cjson = cjson_source(cjson_dir())
            compile_cmd = [
                *cc, "-std=c11", "-D_GNU_SOURCE", "-Wall", "-Wextra", "-Werror",
                # The fake ESP_LOG macros drop their arguments.
                "-Wno-unused-parameter", "-Wno-unused-variable", "-Wno-unused-but-set-variable",
                "-g", "-O1", *sanitizers,
                "-DLINK_FAKE_CUSTOM_TASKS", "-DLINK_FAKE_CUSTOM_HEAP_CAPS",
                *cjson[:2],   # the real cJSON.h, ahead of link_fakes' own
                "-I", str(TESTS / "sound_play_fakes"),
                "-I", str(TESTS / "image_fetch_fakes"),
                "-I", str(TESTS / "link_fakes"),
                "-I", str(ROOT / "components" / "muse"),
                "-I", str(ROOT / "main"),
                str(TESTS / "link_sound_play_harness.c"), str(wrapped), str(ROOT / "main" / "mg_face_core.c"),
                *cjson[2:], "-lm", "-o", str(binary),
            ]
            built = subprocess.run(compile_cmd, cwd=ROOT, text=True, capture_output=True)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            env = os.environ.copy()
            if sanitizers:
                env["ASAN_OPTIONS"] = "abort_on_error=1"
                env["UBSAN_OPTIONS"] = "halt_on_error=1:print_stacktrace=1"
            ran = subprocess.run([str(binary)], cwd=ROOT, text=True, capture_output=True, env=env, timeout=120)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            self.assertIn("sound_play harness: ok", ran.stdout)

    def test_gated_on_its_own_option_in_both_places(self) -> None:
        # Advertised and handled under CONFIG_MUSE_SOUND_PLAY alone, never CONFIG_MUSE_HATCH by itself.
        for name in ("main/noise_control.cpp", "main/app.c"):
            source = (ROOT / name).read_text()
            at = source.index('"sound.play"')
            gate = source.rindex("#if ", 0, at)
            self.assertTrue(source.startswith("#if CONFIG_MUSE_SOUND_PLAY\n", gate), name)
            self.assertNotIn("#endif", source[gate:at], name)
        kconfig = (ROOT / "main" / "Kconfig.projbuild").read_text()
        option = kconfig[kconfig.index("config MUSE_SOUND_PLAY\n"):]
        option = option[:option.index("help")]
        for needed in ("MUSE_VOICE_SESSION", "SPIRAM", "HOMEHUB_DAEMON_REQUESTS"):
            self.assertIn(needed, option)
        # Every board with no speaker (no audio_init) is left out.
        boards = ROOT / "components" / "muse" / "boards"
        for source in sorted(boards.glob("board_*.c")):
            text = source.read_text()
            if "muse_board_get" not in text or "power_test" in source.name or ".audio_init" in text:
                continue
            symbol = "MUSE_BOARD_" + source.stem[len("board_"):].upper()
            self.assertIn(f"!{symbol}", option, f"{source.name} has no speaker")
        # No classic ESP32 (the Core2's bank-switched PSRAM, the StickC Plus2's 2 MB): its memory for a sound isn't
        # measured. Every board with 2 MB of PSRAM (its overlay's header says so) is left out, by that, its compact
        # buffers or by name.
        self.assertIn("depends on !IDF_TARGET_ESP32\n", option)
        self.assertIn("!MUSE_VOICE_SESSION_COMPACT_BUFFERS", option)
        classic = {o.name for o in (ROOT / "devices").glob("sdkconfig.muse-*")
                   if 'CONFIG_IDF_TARGET="esp32"\n' in o.read_text()}
        self.assertTrue({"sdkconfig.muse-m5stack-core2", "sdkconfig.muse-m5stack-stickc-plus2"} <= classic, classic)
        small = 0
        for overlay in sorted((ROOT / "devices").glob("sdkconfig.muse-*")):
            text = overlay.read_text()
            header = " ".join(line.lstrip("# ").strip() for line in text.splitlines() if line.startswith("#"))
            if not re.search(r"\b2 MB (embedded )?(quad |octal )?PSRAM", header):
                continue
            small += 1
            board = re.search(r"^CONFIG_(MUSE_BOARD_\w+)=y$", text, re.M).group(1)
            self.assertTrue(overlay.name in classic or "CONFIG_MUSE_HATCH_COMPACT_BUFFERS=y" in text
                            or f"!{board}" in option, overlay.name)
        self.assertGreaterEqual(small, 2)


if __name__ == "__main__":
    unittest.main()
