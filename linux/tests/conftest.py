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

"""Tests don't depend on the trust store or proxy settings of the machine that runs them."""

from __future__ import annotations

import pytest

from musegadget import config, tls


@pytest.fixture(autouse=True)
def _trust_store_is_clean(request, monkeypatch):
    if request.module.__name__.endswith("test_tls"):
        return      # test_tls checks the trust store itself
    monkeypatch.setattr(tls, "trust_store_problem", lambda: None)
    monkeypatch.setattr(tls, "trust_store_warning", lambda: None)


@pytest.fixture(autouse=True)
def _no_proxy_from_the_environment(monkeypatch):
    for name in ("https_proxy", "HTTPS_PROXY", "http_proxy", "HTTP_PROXY",
                 "all_proxy", "ALL_PROXY", "no_proxy", "NO_PROXY"):
        monkeypatch.delenv(name, raising=False)


@pytest.fixture(autouse=True)
def _no_service_of_the_machine(tmp_path, monkeypatch):
    # A voice call asks the local service for the device's commands: never the one this machine may run.
    monkeypatch.setenv(config.SOCKET_ENV, str(tmp_path / "no-service.sock"))
