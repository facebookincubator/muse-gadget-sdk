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
"""Verify no-PSRAM board overlays configure mbedTLS for internal RAM."""

from pathlib import Path
import unittest

DEVICES_DIR = Path(__file__).resolve().parents[1] / "devices"
MAX_NOPSRAM_SSL_OUT_CONTENT_LEN = 4096


def _parse_overlay(path: Path) -> dict[str, str]:
    settings: dict[str, str] = {}
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, value = line.split("=", 1)
        settings[key.strip()] = value.strip()
    return settings


class NoPsramOverlaysTest(unittest.TestCase):
    def test_nopsram_overlays_include_mbedtls_block(self):
        overlays = sorted(DEVICES_DIR.glob("sdkconfig.*"))
        self.assertTrue(overlays, f"no sdkconfig overlays found under {DEVICES_DIR}")

        checked = 0
        for overlay in overlays:
            settings = _parse_overlay(overlay)
            if settings.get("CONFIG_SPIRAM") != "n":
                continue
            checked += 1
            with self.subTest(overlay=overlay.name):
                self.assertEqual(
                    settings.get("CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC"),
                    "y",
                    f"{overlay.name} disables PSRAM without CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC=y",
                )
                self.assertEqual(
                    settings.get("CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC"),
                    "n",
                    f"{overlay.name} disables PSRAM without CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=n",
                )
                out_len_raw = settings.get("CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN")
                self.assertIsNotNone(
                    out_len_raw,
                    f"{overlay.name} disables PSRAM without CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN",
                )
                self.assertRegex(out_len_raw, r"^\d+$")
                self.assertLessEqual(
                    int(out_len_raw),
                    MAX_NOPSRAM_SSL_OUT_CONTENT_LEN,
                    f"{overlay.name} leaves CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN={out_len_raw} too high for no-PSRAM",
                )

        self.assertGreater(checked, 0, "expected at least one CONFIG_SPIRAM=n overlay")


if __name__ == "__main__":
    unittest.main()
