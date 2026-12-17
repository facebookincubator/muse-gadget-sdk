# Copyright (c) Meta Platforms, Inc. and affiliates.
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at http://www.apache.org/licenses/LICENSE-2.0
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""Run the real settings store's Display > Rotation save against NVS that refuses, half-finishes or takes back writes:
it reports saved exactly when a restart would load the new turn (tests/rotation_settings_harness.c)."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from test_muse_ptt_ui import FAKE_HEADERS, LINK_GC  # noqa: E402
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]


class RotationSettings(unittest.TestCase):
    def test_saved_exactly_when_the_store_holds_it(self):
        with tempfile.TemporaryDirectory() as tmp:
            stage = Path(tmp)
            for source in (ROOT / 'components/muse').glob('*.h'):
                shutil.copyfile(source, stage / source.name)
            shutil.copyfile(ROOT / 'components/muse/muse_settings.c', stage / 'muse_settings.c')
            shutil.copyfile(ROOT / 'tests/muse_ptt_ui_fakes.h', stage / 'muse_ptt_ui_fakes.h')
            for name in FAKE_HEADERS:
                p = stage / name
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text('#include "muse_ptt_ui_fakes.h"\n')
            (stage / 'sdkconfig.h').write_text('#define CONFIG_MUSE_DEFAULT_VOLUME 20\n')
            exe = str(stage / 'rotation')
            subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                            '-Wno-unused-parameter', '-Wno-unused-function', '-ffunction-sections', '-fdata-sections',
                            *LINK_GC, *sanitizer_flags(), '-include', str(ROOT / 'tests/host_compat.h'), '-I', tmp,
                            str(ROOT / 'tests/rotation_settings_harness.c'), '-o', exe], check=True)
            run = subprocess.run([exe], capture_output=True, text=True,
                                 env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0:halt_on_error=1'})
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertIn('PASS rotation setting', run.stdout)


if __name__ == '__main__':
    unittest.main()
