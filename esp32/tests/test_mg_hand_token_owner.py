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

"""A gadget whose only account is a Muse token set by hand (Settings, the console or phone
setup) is set up for musegadgets: a central without the token proof can't power it off,
erase its offline queue or store a setting, and clearing the token (Settings, a reset or
unpair, a first Link setup) opens it again, as on a gadget never set up. The firmware's
own code runs here: mg_proto.c over muse_settings.c and main/mg_glue.c's
set_up_or_unreadable (tests/mg_hand_token_glue.c, tests/mg_hand_token_owner_harness.c)."""

from __future__ import annotations

import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from test_mg_ble import CORE, MG, PROTOCOLS, ROOT, codec_build, compile_and_run
from test_muse_ptt_ui import FAKE_HEADERS, LINK_GC

MUSE = ROOT / "components" / "muse"
TESTS = ROOT / "tests"


def function(text: str, signature: str) -> str:
    """A function's definition, from its signature to the closing brace at column 0."""
    i = text.index(signature)
    j = text.index("\n}\n", i)
    return text[i:j + 3]


class HandSetTokenIsSetUp(unittest.TestCase):
    def test_owner_commands_follow_the_hand_set_token(self) -> None:
        glue = (ROOT / "main" / "mg_glue.c").read_text()
        with tempfile.TemporaryDirectory(prefix="mg-hand-token-") as tmp:
            stage = Path(tmp)
            for source in MUSE.glob("*.h"):
                shutil.copyfile(source, stage / source.name)
            for name in ("muse_settings.c",):
                shutil.copyfile(MUSE / name, stage / name)
            for name in ("muse_ptt_ui_fakes.h", "muse_settings_reset_harness.c", "mg_hand_token_glue.c"):
                shutil.copyfile(TESTS / name, stage / name)
            for name in FAKE_HEADERS:
                p = stage / name
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text('#include "muse_ptt_ui_fakes.h"\n')
            (stage / "sdkconfig.h").write_text("#define CONFIG_MUSE_DEFAULT_VOLUME 20\n#define CONFIG_MUSE_WAKEWORD_ENABLE 1\n"
                                               "#define CONFIG_MUSE_PHOTO_NOTES 1\n")
            (stage / "glue_set_up.inc").write_text(function(glue, "static bool set_up_or_unreadable(void) {"))
            (stage / "glue_token_observer.inc").write_text(function(glue, "static void hand_token_changed(bool stored) {"))
            obj = stage / "glue.o"
            subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                            "-Wno-unused-parameter", "-Wno-unused-function", "-DESP_ERR_INVALID_ARG=0x102",
                            "-DCONFIG_HOMEHUB_CUSTOM_SERVER_HOSTS=1", "-DCONFIG_MUSE_ENABLED=1",
                            "-ffunction-sections", "-fdata-sections", "-include", str(TESTS / "host_compat.h"),
                            "-I", tmp, "-c", str(stage / "mg_hand_token_glue.c"), "-o", str(obj)], check=True)
            srcs, defs, incs = codec_build(False)
            out = compile_and_run(
                self,
                [TESTS / "mg_hand_token_owner_harness.c", CORE / "src/mg_proto.c", CORE / "src/mg_linkpol.c", CORE / "src/mg_session.c",
                 CORE / "src/mg_ui.c", CORE / "src/mg_queue.c", CORE / "src/mg_route.c", CORE / "src/mg_codec.c", CORE / "src/mg_play.c",
                 CORE / "src/mg_resample.c", ROOT.parent / "xplat/muse_vstream/src/muse_vstream.c", TESTS / "mg_token_proof_ref.c"],
                defs, [MG, MG / "include", CORE / "src", CORE / "include", ROOT.parent / "xplat/muse_vstream/include", PROTOCOLS, *incs],
                extra=[str(obj), *LINK_GC], vendor=srcs)
        for line in ("never set up: allowed", "hand-set token: refused", "hand-set token replaced: refused",
                     "hand-set token cleared: allowed", "hand-set token again: refused",
                     "hand-set token forgotten by a reset: allowed", "hand-set token unreadable: refused",
                     "proven client, hand-set token forgotten by a reset: proof kept, set up unset",
                     "PASS hand-set token"):
            self.assertIn(line, out)


if __name__ == "__main__":
    unittest.main()
