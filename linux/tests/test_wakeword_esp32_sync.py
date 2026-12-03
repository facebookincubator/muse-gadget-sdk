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

"""The Linux runner is the ESP32 runner: same sources, same model, same pins."""

import re
from pathlib import Path

LINUX = Path(__file__).resolve().parents[1]
REPO = LINUX.parent
ESP_WAKEWORD = REPO / "esp32" / "components" / "muse_wakeword"
BUILD = (LINUX / "wakeword" / "build.sh").read_text()


def test_registry_pins_match_the_firmware():
    manifest = (ESP_WAKEWORD / "idf_component.yml").read_text()
    pins = dict(re.findall(r'^  ([a-z0-9-]+/[a-z0-9_-]+):\n    version: "==([^"]+)"', manifest, re.M))
    archives = dict(re.findall(r'"([a-z0-9-]+/[a-z0-9_-]+)\|([^|]+)\|', BUILD))
    assert pins == {name: archives[name] for name in pins}
    for name, version, file, sha in re.findall(r'"([a-z0-9-]+/[a-z0-9_-]+)\|([^|]+)\|([^|]+)\|([0-9a-f]{64})"', BUILD):
        assert file.endswith(f"-v{version}.zip") and name.split("/")[1] in file


def test_shipped_metadata_has_no_local_paths():
    for path in (ESP_WAKEWORD / "models").iterdir():
        if path.suffix in (".json", ".md"):
            text = path.read_text()
            assert "/Users/" not in text and "/home/" not in text, path
