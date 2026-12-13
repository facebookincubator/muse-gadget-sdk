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

"""Host checks for AEC frame packing, reference delay, and fallback."""

import os
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class SoftwareAEC(unittest.TestCase):
    def test_frame_alignment_and_fallback(self):
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / 'muse_aec_harness'
            command = [*shlex.split(os.environ.get('CC', 'cc')), '-std=c11', '-O1',
                       '-Wall', '-Wextra', '-Werror',
                       '-I', str(ROOT / 'tests/muse_aec_fakes'),
                       '-I', str(ROOT / 'components/muse'),
                       str(ROOT / 'tests/muse_aec_harness.c'),
                       str(ROOT / 'components/muse/muse_aec.c'),
                       '-o', str(binary)]
            subprocess.run(command, check=True, capture_output=True, text=True)
            subprocess.run([binary], check=True, capture_output=True, text=True)


if __name__ == '__main__':
    unittest.main()
