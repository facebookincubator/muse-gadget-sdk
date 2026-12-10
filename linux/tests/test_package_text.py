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

"""What people read about the package and its service names a Muse Gadget."""

from __future__ import annotations

from importlib import resources
from pathlib import Path

import pytest

DATA = ("musegadget.service", "musegadget.openrc")   # `systemctl status`, `rc-service ... describe`


@pytest.mark.parametrize("name", ("pyproject.toml",) + DATA)
def test_the_package_and_its_service_say_muse_gadget(name):
    if name == "pyproject.toml":
        text = (Path(__file__).resolve().parents[1] / name).read_text(encoding="utf-8")
    else:
        text = (resources.files("musegadget") / "data" / name).read_text(encoding="utf-8")
    assert "Home Link" not in text
    assert "Muse Gadget" in text
