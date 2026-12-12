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

"""The hands-free wake word's build contract (CONFIG_HOMEHUB_WAKE_WORD)."""

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def kconfig_block(name):
    text = (ROOT / "main" / "Kconfig.projbuild").read_text()
    match = re.search(rf"^    config {name}\n(.*?)(?=^    \S|\Z)", text, re.M | re.S)
    assert match, name
    return match.group(1)


def partitions():
    rows = []
    for line in (ROOT / "partitions.csv").read_text().splitlines():
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        name, _type, _subtype, offset, size = [c.strip() for c in line.split(",")[:5]]
        size = int(size[:-1]) * 1024 * 1024 if size.endswith("M") else int(size, 0)
        rows.append((name, int(offset, 0), size))
    return rows


class WakeWordConfigTest(unittest.TestCase):
    def test_option_needs_voice_and_stays_off_with_ble_audio(self):
        block = kconfig_block("HOMEHUB_WAKE_WORD")
        self.assertIn("depends on HOMEHUB_VOICE && !MUSE_GADGET_BLE_AUDIO", block)
        self.assertIn("default n", block)

    def test_xvf3800_turns_on_the_jarvis_model(self):
        config = (ROOT / "devices" / "sdkconfig.seeed-respeaker-xvf3800").read_text()
        self.assertRegex(config, r"(?m)^CONFIG_HOMEHUB_WAKE_WORD=y$")
        self.assertRegex(config, r"(?m)^CONFIG_SR_WN_WN9_JARVIS_TTS=y$")

    def test_model_partition_fits_8mb_flash_without_overlap(self):
        rows = sorted(partitions(), key=lambda r: r[1])
        model = [r for r in rows if r[0] == "model"]
        self.assertEqual(len(model), 1)
        for (_, offset, size), (_, next_offset, _) in zip(rows, rows[1:]):
            self.assertLessEqual(offset + size, next_offset)
        _, offset, size = model[0]
        self.assertLessEqual(offset + size, 8 * 1024 * 1024)

    def test_esp_sr_is_only_fetched_with_the_wake_word(self):
        manifest = (ROOT / "main" / "idf_component.yml").read_text()
        self.assertRegex(
            manifest,
            r"espressif/esp-sr:\s*\n\s*version: \"[^\"]+\"\s*\n\s*rules:\s*\n"
            r"\s*- if: '\$CONFIG\{HOMEHUB_WAKE_WORD\} == True'",
        )
        cmake = (ROOT / "main" / "CMakeLists.txt").read_text()
        self.assertRegex(cmake, r"if\(CONFIG_HOMEHUB_WAKE_WORD\)\s*\n\s*list\(APPEND GADGET_SRCS \"wake_word.c\"\)")

    def test_feed_never_resets_the_detector(self):
        # clean() after detect() panicked the quantized model in model_clean
        # on the first detection; ESP-SR's detect loop never calls it.
        source = (ROOT / "main" / "wake_word.c").read_text()
        code = re.sub(r"/\*.*?\*/|//[^\n]*", "", source, flags=re.S)
        self.assertNotRegex(code, r"->\s*clean\s*\(")


if __name__ == "__main__":
    unittest.main()
