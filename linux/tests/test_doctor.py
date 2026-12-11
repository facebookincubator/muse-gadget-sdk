# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

from __future__ import annotations

import errno
import json
import os
import platform
import subprocess
from pathlib import Path
from typing import Literal
from unittest.mock import Mock

import pytest

from musegadget import cli, config, doctor

TOKEN: str = "mgst_" + "A" * 42 + "w"


@pytest.fixture(autouse=True)
def systemd_host(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    """Checks see a systemd host, whatever runs the tests."""
    monkeypatch.setattr(doctor, "OPENRC_SOFTLEVEL", tmp_path / "no-openrc-softlevel")
    monkeypatch.setattr(doctor, "DINIT_SOCKET", tmp_path / "no-dinit-socket")


@pytest.mark.parametrize("saved", ["{", "[]", "{}", '"secret"',
                                   '{"access_token": "secret", "refresh_token": " "}'])
def test_invalid_pairing_is_reported_without_echoing_contents(
    tmp_path: Path, saved: str,
) -> None:
    (tmp_path / config.PAIRING_FILE).write_text(saved, encoding="utf-8")
    result: doctor.CheckResult = doctor.check_pairing(tmp_path)
    assert result["status"] == "FAIL"
    assert "pair" in result["hint"]
    assert "secret" not in doctor.format_check(result)


@pytest.mark.parametrize("stamp", [None, "123", True, -1, float("nan"), float("inf")])
def test_invalid_pairing_timestamp_is_reported(tmp_path: Path, stamp: object) -> None:
    config.save_json(config.PAIRING_FILE, {
        "access_token": "secret-access", "refresh_token": "secret-refresh",
        "access_token_saved_at": stamp,
    }, tmp_path)
    result = doctor.check_pairing(tmp_path)
    assert result["status"] == "FAIL"
    assert "timestamp" in result["detail"]
    assert "secret" not in doctor.format_check(result)


def test_pairing_accepts_saved_tokens_without_creating_identity(tmp_path: Path) -> None:
    (tmp_path / config.PAIRING_FILE).write_text(
        json.dumps({"access_token": "secret-access", "refresh_token": "secret-refresh",
                    "node_id": "gadget-abcdef"}),
        encoding="utf-8",
    )
    before: bytes = (tmp_path / config.PAIRING_FILE).read_bytes()
    result: doctor.CheckResult = doctor.check_pairing(tmp_path)
    assert result["status"] == "OK"
    assert "secret" not in doctor.format_check(result)
    assert (tmp_path / config.PAIRING_FILE).read_bytes() == before
    assert not (tmp_path / config.IDENTITY_FILE).exists()


def test_pairing_without_a_node_id_is_reported(tmp_path: Path) -> None:
    # Made before ids were stored: its tokens are another id's.
    config.save_json(config.PAIRING_FILE, {
        "access_token": "secret-access", "refresh_token": "secret-refresh",
    }, tmp_path)
    result = doctor.check_pairing(tmp_path)
    assert result["status"] == "FAIL"
    assert "node id" in result["detail"] and "pair --force" in result["hint"]
    assert "secret" not in doctor.format_check(result)


def test_missing_pairing_leaves_directory_absent(tmp_path: Path) -> None:
    directory: Path = tmp_path / "not-created"
    assert doctor.check_pairing(directory)["status"] == "FAIL"
    assert not directory.exists()


def test_non_utf8_pairing_is_reported(tmp_path: Path) -> None:
    (tmp_path / config.PAIRING_FILE).write_bytes(b"\xff")
    assert doctor.check_pairing(tmp_path)["status"] == "FAIL"


@pytest.mark.parametrize("error", [PermissionError(errno.EACCES, "secret"),
                                  OSError(errno.EIO, "secret")])
def test_unreadable_pairing_is_reported_without_exception_contents(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, error: OSError,
) -> None:
    monkeypatch.setattr(Path, "read_text", Mock(side_effect=error))
    result: doctor.CheckResult = doctor.check_pairing(tmp_path)
    assert result["status"] == "FAIL"
    assert "read" in result["detail"]
    assert "secret" not in doctor.format_check(result)


@pytest.mark.parametrize("token,status", [(TOKEN, "OK"), ("", "FAIL"), ("secret", "FAIL")])
def test_sdk_token_checks_format_without_echoing_it(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, token: str, status: str,
) -> None:
    monkeypatch.delenv(config.SDK_TOKEN_ENV, raising=False)
    (tmp_path / config.SDK_TOKEN_FILE).write_text(token, encoding="utf-8")
    result: doctor.CheckResult = doctor.check_sdk_token(tmp_path)
    assert result["status"] == status
    assert TOKEN not in doctor.format_check(result)
    assert "secret" not in doctor.format_check(result)


def test_sdk_token_uses_existing_environment_precedence(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
) -> None:
    monkeypatch.setenv(config.SDK_TOKEN_ENV, TOKEN)
    monkeypatch.setattr(Path, "read_bytes", Mock(side_effect=PermissionError))
    assert doctor.check_sdk_token(tmp_path)["status"] == "OK"


def test_missing_sdk_token_is_reported(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.delenv(config.SDK_TOKEN_ENV, raising=False)
    result: doctor.CheckResult = doctor.check_sdk_token(tmp_path)
    assert result["status"] == "FAIL"
    assert "No SDK token" in result["detail"]


@pytest.mark.parametrize("error", [PermissionError(errno.EACCES, "secret"),
                                  OSError(errno.EIO, "secret")])
def test_sdk_token_read_errors_are_not_treated_as_absent(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, error: OSError,
) -> None:
    monkeypatch.delenv(config.SDK_TOKEN_ENV, raising=False)
    monkeypatch.setattr(Path, "read_bytes", Mock(side_effect=error))
    result: doctor.CheckResult = doctor.check_sdk_token(tmp_path)
    assert result["status"] == "FAIL"
    assert "Cannot read" in result["detail"]
    assert "secret" not in doctor.format_check(result)


@pytest.mark.parametrize("code,output,status", [(0, "active\n", "OK"),
                                              (3, "inactive\n", "FAIL"),
                                              (4, "unknown\n", "FAIL"),
                                              (1, "active\n", "FAIL")])
def test_service_checks_both_state_and_exit_code(
    monkeypatch: pytest.MonkeyPatch, code: int, output: str, status: str,
) -> None:
    monkeypatch.setattr(doctor.shutil, "which", Mock(return_value="/usr/bin/systemctl"))
    run: Mock = Mock(return_value=subprocess.CompletedProcess([], code, output, "secret"))
    monkeypatch.setattr(doctor.subprocess, "run", run)
    result: doctor.CheckResult = doctor.check_service()
    assert result["status"] == status
    assert "secret" not in doctor.format_check(result)
    assert run.call_args.args[0] == ["/usr/bin/systemctl", "--no-pager", "is-active", "musegadget.service"]
    assert run.call_args.kwargs["timeout"] > 0   # doctor never hangs on a tool


@pytest.mark.parametrize("code,status", [(0, "OK"), (3, "FAIL"), (32, "FAIL")])
def test_openrc_service_is_checked_with_rc_service(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, code: int, status: str,
) -> None:
    softlevel: Path = tmp_path / "softlevel"
    softlevel.write_text("default\n", encoding="utf-8")
    monkeypatch.setattr(doctor, "OPENRC_SOFTLEVEL", softlevel)
    monkeypatch.setattr(doctor.shutil, "which", Mock(side_effect=lambda name: f"/sbin/{name}"))
    run: Mock = Mock(return_value=subprocess.CompletedProcess([], code, " * status: x\n", "secret"))
    monkeypatch.setattr(doctor.subprocess, "run", run)
    result: doctor.CheckResult = doctor.check_service()
    assert result["status"] == status
    assert "systemctl" not in doctor.format_check(result)
    assert "secret" not in doctor.format_check(result)
    assert run.call_args.args[0] == ["/sbin/rc-service", "musegadget", "status"]
    assert run.call_args.kwargs["timeout"] > 0   # doctor never hangs on a tool


@pytest.mark.parametrize("code,status", [(0, "OK"), (1, "FAIL")])
def test_dinit_service_is_checked_with_dinitctl(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, code: int, status: str,
) -> None:
    socket: Path = tmp_path / "dinitctl"
    socket.write_text("", encoding="utf-8")
    monkeypatch.setattr(doctor, "DINIT_SOCKET", socket)
    monkeypatch.setattr(doctor.shutil, "which", Mock(side_effect=lambda name: f"/sbin/{name}"))
    run: Mock = Mock(return_value=subprocess.CompletedProcess([], code, "musegadget: x\n", "secret"))
    monkeypatch.setattr(doctor.subprocess, "run", run)
    result: doctor.CheckResult = doctor.check_service()
    assert result["status"] == status
    assert "systemctl" not in doctor.format_check(result)
    assert "secret" not in doctor.format_check(result)
    assert run.call_args.args[0] == ["/sbin/dinitctl", "is-started", "musegadget"]
    assert run.call_args.kwargs["timeout"] > 0   # doctor never hangs on a tool


def test_missing_systemctl_has_actionable_failure(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(doctor.shutil, "which", Mock(return_value=None))
    result: doctor.CheckResult = doctor.check_service()
    assert result["status"] == "FAIL"
    assert "systemd" in result["hint"]


@pytest.mark.parametrize("error", [subprocess.TimeoutExpired("secret", 5),
                                  OSError(errno.EACCES, "secret")])
def test_service_execution_errors_are_reported(
    monkeypatch: pytest.MonkeyPatch, error: Exception,
) -> None:
    monkeypatch.setattr(doctor.shutil, "which", Mock(return_value="/usr/bin/systemctl"))
    monkeypatch.setattr(doctor.subprocess, "run", Mock(side_effect=error))
    result: doctor.CheckResult = doctor.check_service()
    assert result["status"] == "FAIL"
    assert "secret" not in doctor.format_check(result)


@pytest.mark.parametrize("code,output,status", [(0, "Controller ab\n\tPowered: yes\n", "OK"),
                                              (0, "\tPowered: no\n", "WARN"),
                                              (0, "No default controller available\n", "WARN"),
                                              (1, "\tPowered: yes\n", "WARN")])
def test_bluetooth_checks_default_controller_power(
    monkeypatch: pytest.MonkeyPatch, code: int, output: str, status: str,
) -> None:
    monkeypatch.setattr(doctor.shutil, "which", Mock(return_value="/usr/bin/bluetoothctl"))
    run: Mock = Mock(return_value=subprocess.CompletedProcess([], code, output, "secret"))
    monkeypatch.setattr(doctor.subprocess, "run", run)
    result: doctor.CheckResult = doctor.check_bluetooth()
    assert result["status"] == status
    assert "secret" not in doctor.format_check(result)
    assert run.call_args.args[0] == ["/usr/bin/bluetoothctl", "show"]
    assert run.call_args.kwargs["timeout"] > 0   # doctor never hangs on a tool


def test_missing_bluetooth_tool_is_only_a_warning(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(doctor.shutil, "which", Mock(return_value=None))
    assert doctor.check_bluetooth()["status"] == "WARN"


@pytest.mark.parametrize("error", [subprocess.TimeoutExpired("secret", 5),
                                  OSError(errno.EACCES, "secret")])
def test_bluetooth_execution_errors_are_reported(
    monkeypatch: pytest.MonkeyPatch, error: Exception,
) -> None:
    monkeypatch.setattr(doctor.shutil, "which", Mock(return_value="/usr/bin/bluetoothctl"))
    monkeypatch.setattr(doctor.subprocess, "run", Mock(side_effect=error))
    result: doctor.CheckResult = doctor.check_bluetooth()
    assert result["status"] == "WARN"
    assert "secret" not in doctor.format_check(result)


@pytest.mark.parametrize("code,output,status", [(0, "\tstate = running\n", "OK"),
                                              (0, "\tstate = not running\n", "FAIL"),
                                              (113, "", "FAIL")])
def test_mac_service_is_the_users_launch_agent(
    monkeypatch: pytest.MonkeyPatch, code: int, output: str, status: str,
) -> None:
    run: Mock = Mock(return_value=subprocess.CompletedProcess([], code, output, "secret"))
    monkeypatch.setattr(doctor.subprocess, "run", run)
    result: doctor.CheckResult = doctor.check_launch_agent()
    assert result["status"] == status
    assert "secret" not in doctor.format_check(result)
    assert run.call_args.args[0][:2] == ["launchctl", "print"]
    assert run.call_args.args[0][2] == f"gui/{os.getuid()}/musegadget"


def test_a_mac_without_the_command_line_tools_is_warned_it_cant_pair(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(doctor.subprocess, "run", Mock(return_value=subprocess.CompletedProcess([], 2, b"", b"")))
    result: doctor.CheckResult = doctor.check_developer_tools()
    assert result["status"] == "WARN"
    assert "xcode-select --install" in result["hint"]


def test_doctor_on_a_mac_checks_the_launch_agent_and_build_tools(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
) -> None:
    monkeypatch.setattr(doctor.platform, "system", Mock(return_value="Darwin"))
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path))
    monkeypatch.setattr(doctor, "check_service", Mock(side_effect=AssertionError("no systemd on a Mac")))
    monkeypatch.setattr(doctor, "check_bluetooth", Mock(side_effect=AssertionError("no BlueZ on a Mac")))
    monkeypatch.setattr(doctor.subprocess, "run", Mock(return_value=subprocess.CompletedProcess([], 0, "", "")))
    monkeypatch.setattr(doctor.network, "is_online", Mock(return_value=True))
    results: tuple[doctor.CheckResult, ...] = doctor.run_checks()
    assert [(result["name"], result["status"]) for result in results][2:4] == [("Service", "FAIL"), ("Bluetooth", "OK")]


@pytest.mark.parametrize("online,status", [(True, "OK"), (False, "FAIL")])
def test_network_reuses_setup_probe_with_timeout(
    monkeypatch: pytest.MonkeyPatch, online: bool, status: str,
) -> None:
    probe: Mock = Mock(return_value=online)
    monkeypatch.setattr(doctor.network, "is_online", probe)
    assert doctor.check_network()["status"] == status
    assert probe.call_args.kwargs["timeout"] > 0


@pytest.mark.parametrize("online,status,words", [
    (True, "OK", "reachable on port 443 through the proxy"),
    (False, "FAIL", "Could not reach"),
])
def test_network_names_the_proxy_without_its_credentials(
    monkeypatch: pytest.MonkeyPatch, online: bool, status: str, words: str,
) -> None:
    monkeypatch.setattr(doctor.network, "api_proxy",
                        Mock(return_value="http://user:secret@proxy.example:3128"))
    probe: Mock = Mock(return_value=online)
    monkeypatch.setattr(doctor.network, "is_online", probe)
    result: doctor.CheckResult = doctor.check_network()
    assert result["status"] == status
    assert words in result["detail"] and "http://proxy.example:3128" in result["detail"]
    assert "secret" not in doctor.format_check(result) and "user" not in doctor.format_check(result)
    assert probe.call_args.kwargs["timeout"] > 0


def test_network_fails_on_an_unsupported_proxy_without_probing(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    monkeypatch.setattr(doctor.network, "api_proxy", Mock(return_value="socks5://proxy.example:1080"))
    probe: Mock = Mock(side_effect=AssertionError("must not probe"))
    monkeypatch.setattr(doctor.network, "is_online", probe)
    result: doctor.CheckResult = doctor.check_network()
    assert result["status"] == "FAIL"
    assert "not an http:// proxy" in result["detail"]
    assert "HTTP CONNECT proxies only" in result["hint"]


@pytest.mark.parametrize("problem", [
    "the system trust store still trusts emSign ECC Root CA - G3",
    "can't read the system trust store",
])
def test_trust_store_fails_while_musegadget_would_refuse_to_connect(
    monkeypatch: pytest.MonkeyPatch, problem: str,
) -> None:
    monkeypatch.setattr(doctor.tls, "trust_store_problem", Mock(return_value=problem))
    monkeypatch.setattr(doctor.tls, "trust_store_warning",
                        Mock(return_value="the system trust store still trusts emSign Root CA - C1"))
    result: doctor.CheckResult = doctor.check_trust_store()
    assert result["status"] == "FAIL"     # a failure wins over the retired-root warning
    assert problem[1:] in result["detail"]
    assert "update your ca-certificates package" in result["hint"].lower()


def test_trust_store_is_ok_without_distrusted_roots(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(doctor.tls, "trust_store_problem", Mock(return_value=None))
    monkeypatch.setattr(doctor.tls, "trust_store_warning", Mock(return_value=None))
    assert doctor.check_trust_store()["status"] == "OK"


def test_trust_store_warns_about_retired_roots(monkeypatch: pytest.MonkeyPatch) -> None:
    warning = ("the system trust store still trusts emSign ECC Root CA - C3, "
               "emSign Root CA - C1, which Mozilla has retired")
    monkeypatch.setattr(doctor.tls, "trust_store_problem", Mock(return_value=None))
    monkeypatch.setattr(doctor.tls, "trust_store_warning", Mock(return_value=warning))
    result: doctor.CheckResult = doctor.check_trust_store()
    assert result["status"] == "WARN"
    assert warning[1:] in result["detail"] and "still connects" in result["detail"]
    assert "deselect it in the system trust store" in result["hint"]


@pytest.mark.parametrize("status,exit_code", [("OK", 0), ("FAIL", 1), ("WARN", 0)])
def test_cli_renders_checks_and_sets_exit_status(
    monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str],
    status: Literal["OK", "FAIL", "WARN"], exit_code: int,
) -> None:
    result: doctor.CheckResult = {"name": "Test", "status": status, "detail": "Checked.",
                                  "hint": "Next step."}
    monkeypatch.setattr(doctor, "run_checks", Mock(return_value=(result,)))
    assert cli.main(["doctor"]) == exit_code
    output: str = capsys.readouterr().out
    assert f"[{status}] Test: Checked." in output
    assert "Next step." in output


def test_unsupported_platform_does_not_probe_or_create_state(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
) -> None:
    monkeypatch.setattr(doctor.platform, "system", Mock(return_value="Windows"))
    probe: Mock = Mock(side_effect=AssertionError("must not probe"))
    monkeypatch.setattr(doctor.network, "is_online", probe)
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path / "absent"))
    assert cli.main(["doctor"]) == 1
    assert not (tmp_path / "absent").exists()
    probe.assert_not_called()


def test_doctor_continues_after_failures_without_changing_saved_files(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch,
) -> None:
    monkeypatch.setattr(doctor.platform, "system", Mock(return_value="Linux"))
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path))
    monkeypatch.delenv(config.SDK_TOKEN_ENV, raising=False)
    (tmp_path / config.PAIRING_FILE).write_bytes(b"broken-secret")
    (tmp_path / config.SDK_TOKEN_FILE).write_text(TOKEN, encoding="utf-8")
    before: dict[str, bytes] = {path.name: path.read_bytes() for path in tmp_path.iterdir()}
    monkeypatch.setattr(doctor.shutil, "which", Mock(return_value=None))
    monkeypatch.setattr(doctor.network, "is_online", Mock(return_value=True))
    monkeypatch.setattr(doctor.tls, "trust_store_problem", Mock(return_value=None))
    monkeypatch.setattr(doctor.tls, "trust_store_warning", Mock(return_value=None))
    results: tuple[doctor.CheckResult, ...] = doctor.run_checks()
    assert [result["status"] for result in results] == ["FAIL", "OK", "FAIL", "WARN", "OK", "OK"]
    assert {path.name: path.read_bytes() for path in tmp_path.iterdir()} == before


@pytest.mark.skipif(platform.system() != "Darwin", reason="a Mac's hint")
def test_an_unpaired_mac_is_told_to_pair_without_sudo(tmp_path: Path) -> None:
    assert doctor.check_pairing(tmp_path)["hint"].startswith("Run musegadget pair")

