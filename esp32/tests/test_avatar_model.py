# Copyright (c) Meta Platforms, Inc. and affiliates.
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at http://www.apache.org/licenses/LICENSE-2.0
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""Run the real metadata/cache adapter under ASan and UBSan."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_cjson import cjson_dir, require_cjson  # noqa: E402
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
class AvatarModel(unittest.TestCase):
    def test_metadata_and_cache_failures(self):
        cjson = require_cjson(cjson_dir()) / "cJSON.c"
        with tempfile.TemporaryDirectory() as tmp:
            for matte in ([], ["-DCONFIG_MUSE_AVATAR_WHITE_MATTE=1"]):   # without and with the white matte
                exe = str(Path(tmp) / ("model-matte" if matte else "model"))
                subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=c11",
                                "-Wall", "-Wextra", "-Werror", "-Wno-deprecated-declarations", "-D_POSIX_C_SOURCE=200809L", *sanitizer_flags(), *matte, "-I", str(ROOT / "main"),
                                "-I", str(cjson.parent), str(ROOT / "main/avatar_identity.c"),
                                str(ROOT / "main/avatar_cache.c"), str(ROOT / "tests/avatar_model_harness.c"),
                                str(cjson), "-o", exe], check=True)
                subprocess.run([exe,tmp], check=True, env={**os.environ,
                               "ASAN_OPTIONS":"detect_leaks=0:halt_on_error=1"})
