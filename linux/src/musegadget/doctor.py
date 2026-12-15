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

"""Read-only local diagnostics; never pair, rotate tokens, or start services."""

from __future__ import annotations

import json
import os
import platform
import shutil
import subprocess
from pathlib import Path
from typing import Literal, TypedDict

from musegadget import config, network, tls
from musegadget.muse_api import API_BASE


class CheckResult(TypedDict):
    name: str
    status: Literal["OK", "FAIL", "WARN"]
    detail: str
    hint: str


def check_pairing(directory: Path) -> CheckResult:
    """Check saved credential structure without displaying or validating secrets online."""
    path: Path = directory / config.PAIRING_FILE
    try:
        saved: object = json.loads(path.read_text(encoding="utf-8"))
    except FileNotFoundError:
        return {"name": "Pairing", "status": "FAIL", "detail": "No saved pairing.",
                "hint": f"Run {_MUSEGADGET} pair, then add the device in the Muse app."}
    except PermissionError:
        return {"name": "Pairing", "status": "FAIL", "detail": "Cannot read saved pairing.",
                "hint": "Run sudo musegadget doctor to read the root-owned state directory."}
    except ValueError:
        return {"name": "Pairing", "status": "FAIL", "detail": "Saved pairing is not valid JSON.",
                "hint": f"Run {_MUSEGADGET} pair --force to pair again."}
    except OSError as exc:
        return {"name": "Pairing", "status": "FAIL",
                "detail": f"Cannot read saved pairing (OS error {exc.errno}).",
                "hint": f"Check the state directory: {directory}."}
    problem = config.pairing_problem(saved)
    if problem is not None:
        return {"name": "Pairing", "status": "FAIL", "detail": problem,
                "hint": f"Run {_MUSEGADGET} pair --force to pair again."}
    return {"name": "Pairing", "status": "OK", "detail": "Device tokens are saved.",
            "hint": "This checks local structure, not whether Muse accepts the tokens."}


# A Mac runs it in the user's own account.
_MUSEGADGET = "musegadget" if platform.system() == "Darwin" else "sudo musegadget"


def check_sdk_token(directory: Path) -> CheckResult:
    """Reuse SDK token validation, checking file access before its optional-file reader."""
    if not os.environ.get(config.SDK_TOKEN_ENV) and not config.sdk_token_in_keychain(directory):
        try:
            (directory / config.SDK_TOKEN_FILE).read_bytes()
        except FileNotFoundError:
            return {"name": "SDK token", "status": "FAIL", "detail": "No SDK token file.",
                    "hint": "Run bash install.sh --sdk-token TOKEN with a token from gadgets.muse.ai."}
        except PermissionError:
            return {"name": "SDK token", "status": "FAIL", "detail": "Cannot read SDK token file.",
                    "hint": "Run sudo musegadget doctor to read the root-owned state directory."}
        except OSError as exc:
            return {"name": "SDK token", "status": "FAIL",
                    "detail": f"Cannot read SDK token file (OS error {exc.errno}).",
                    "hint": f"Check the state directory: {directory}."}
    try:
        token: str | None = config.sdk_token(directory)
    except ValueError:
        return {"name": "SDK token", "status": "FAIL", "detail": "SDK token format is invalid.",
                "hint": "Copy a fresh token from gadgets.muse.ai; check MUSEGADGET_SDK_TOKEN too."}
    if token is None:
        return {"name": "SDK token", "status": "FAIL", "detail": "SDK token is empty.",
                "hint": "Run bash install.sh in a terminal: on a Mac it asks for the token and keeps it in your login "
                        "Keychain." if config.sdk_token_in_keychain(directory) else
                        "Run bash install.sh --sdk-token TOKEN with a token from gadgets.muse.ai."}
    return {"name": "SDK token", "status": "OK", "detail": "SDK token format is valid.",
            "hint": "This does not check expiry or revocation online."}


# OpenRC keeps this file while it runs the system; the installer checks it too.
OPENRC_SOFTLEVEL = Path("/run/openrc/softlevel")

# dinit's control socket, present while the system instance runs; the
# installer checks for it too.
DINIT_SOCKET = Path("/run/dinitctl")


def check_service() -> CheckResult:
    """Inspect the installed service without starting or restarting it."""
    if OPENRC_SOFTLEVEL.exists():
        return check_openrc_service()
    if DINIT_SOCKET.exists():
        return check_dinit_service()
    executable: str | None = shutil.which("systemctl")
    if executable is None:
        return {"name": "Service", "status": "FAIL", "detail": "systemctl is unavailable.",
                "hint": "The standard installer requires Linux with systemd."}
    try:
        result: subprocess.CompletedProcess[str] = subprocess.run(
            [executable, "--no-pager", "is-active", "musegadget.service"],
            capture_output=True, text=True, errors="replace", timeout=5, check=False,
        )
    except subprocess.TimeoutExpired:
        return {"name": "Service", "status": "FAIL", "detail": "systemctl timed out after 5 seconds.",
                "hint": "Inspect sudo systemctl status musegadget."}
    except OSError as exc:
        return {"name": "Service", "status": "FAIL",
                "detail": f"Could not run systemctl (OS error {exc.errno}).",
                "hint": "Inspect sudo systemctl status musegadget."}
    if result.returncode == 0 and result.stdout.strip() == "active":
        return {"name": "Service", "status": "OK", "detail": "musegadget.service is active.",
                "hint": "An active process does not confirm a connected Muse session."}
    return {"name": "Service", "status": "FAIL",
            "detail": f"musegadget.service is not active (systemctl exit {result.returncode}).",
            "hint": "Inspect sudo systemctl status musegadget and sudo journalctl -u musegadget -n 50."}


def check_openrc_service() -> CheckResult:
    """Inspect the installed OpenRC service without starting or restarting it."""
    executable: str | None = shutil.which("rc-service")
    if executable is None:
        return {"name": "Service", "status": "FAIL", "detail": "rc-service is unavailable.",
                "hint": "Check the OpenRC installation."}
    try:
        result: subprocess.CompletedProcess[str] = subprocess.run(
            [executable, "musegadget", "status"],
            capture_output=True, text=True, errors="replace", timeout=5, check=False,
        )
    except subprocess.TimeoutExpired:
        return {"name": "Service", "status": "FAIL", "detail": "rc-service timed out after 5 seconds.",
                "hint": "Inspect sudo rc-service musegadget status."}
    except OSError as exc:
        return {"name": "Service", "status": "FAIL",
                "detail": f"Could not run rc-service (OS error {exc.errno}).",
                "hint": "Inspect sudo rc-service musegadget status."}
    if result.returncode == 0:
        return {"name": "Service", "status": "OK", "detail": "The musegadget service is started.",
                "hint": "An active process does not confirm a connected Muse session."}
    return {"name": "Service", "status": "FAIL",
            "detail": f"The musegadget service is not started (rc-service exit {result.returncode}).",
            "hint": "Inspect sudo rc-service musegadget status and sudo tail -n 50 /var/log/musegadget.log."}


def check_dinit_service() -> CheckResult:
    """Inspect the installed dinit service without starting or restarting it."""
    executable: str | None = shutil.which("dinitctl")
    if executable is None:
        return {"name": "Service", "status": "FAIL", "detail": "dinitctl is unavailable.",
                "hint": "Check the dinit installation."}
    if not os.access(DINIT_SOCKET, os.W_OK):
        # The system instance's socket is root's; an unprivileged doctor
        # cannot ask it anything, which says nothing about the service.
        return {"name": "Service", "status": "WARN",
                "detail": "Cannot query the system dinit as this account.",
                "hint": "Run musegadget doctor as root to check the service."}
    # dinitctl status exits 0 for any loaded service, stopped or failed
    # included; is-started exits 0 only while it is started.
    try:
        result: subprocess.CompletedProcess[str] = subprocess.run(
            [executable, "is-started", "musegadget"],
            capture_output=True, text=True, errors="replace", timeout=5, check=False,
        )
    except subprocess.TimeoutExpired:
        return {"name": "Service", "status": "FAIL", "detail": "dinitctl timed out after 5 seconds.",
                "hint": "Inspect doas dinitctl status musegadget."}
    except OSError as exc:
        return {"name": "Service", "status": "FAIL",
                "detail": f"Could not run dinitctl (OS error {exc.errno}).",
                "hint": "Inspect doas dinitctl status musegadget."}
    if result.returncode == 0:
        return {"name": "Service", "status": "OK", "detail": "The musegadget service is started.",
                "hint": "An active process does not confirm a connected Muse session."}
    return {"name": "Service", "status": "FAIL",
            "detail": f"The musegadget service is not started (dinitctl exit {result.returncode}).",
            "hint": "Inspect doas dinitctl status musegadget and doas tail -n 50 /var/log/musegadget.log."}


def check_bluetooth() -> CheckResult:
    """Check BlueZ's default controller; Bluetooth is needed for pairing, not normal operation."""
    executable: str | None = shutil.which("bluetoothctl")
    if executable is None:
        return {"name": "Bluetooth", "status": "WARN", "detail": "bluetoothctl is unavailable.",
                "hint": "Install BlueZ before pairing. An already-paired gadget can still connect."}
    try:
        result: subprocess.CompletedProcess[str] = subprocess.run(
            [executable, "show"], capture_output=True, text=True, errors="replace", timeout=5, check=False,
        )
    except subprocess.TimeoutExpired:
        return {"name": "Bluetooth", "status": "WARN",
                "detail": "bluetoothctl timed out after 5 seconds.",
                "hint": "Check sudo systemctl status bluetooth before pairing."}
    except OSError as exc:
        return {"name": "Bluetooth", "status": "WARN",
                "detail": f"Could not run bluetoothctl (OS error {exc.errno}).",
                "hint": "Check the BlueZ installation before pairing."}
    if result.returncode == 0 and any(
        line.strip() == "Powered: yes" for line in result.stdout.splitlines()
    ):
        return {"name": "Bluetooth", "status": "OK", "detail": "Default controller is powered on.",
                "hint": "Discovery is only open while musegadget pair is running."}
    return {"name": "Bluetooth", "status": "WARN",
            "detail": f"No powered default controller found (bluetoothctl exit {result.returncode}).",
            "hint": "Check bluetoothctl show and rfkill list before pairing; existing sessions use the network."}


def check_launch_agent() -> CheckResult:
    """Inspect the user's macOS LaunchAgent, which install.sh sets up, without starting or restarting it."""
    agent: str = f"gui/{os.getuid()}/musegadget"
    hint: str = f"Inspect launchctl print {agent} and tail -n 50 ~/Library/Logs/musegadget.log."
    try:
        result: subprocess.CompletedProcess[str] = subprocess.run(
            ["launchctl", "print", agent], capture_output=True, text=True, errors="replace", timeout=5,
            check=False,
        )
    except (OSError, subprocess.TimeoutExpired):
        return {"name": "Service", "status": "FAIL", "detail": "Could not run launchctl.", "hint": hint}
    if result.returncode == 0 and any(line.strip() == "state = running" for line in result.stdout.splitlines()):
        return {"name": "Service", "status": "OK", "detail": "The musegadget LaunchAgent is running.",
                "hint": "A running process does not confirm a connected Muse session."}
    return {"name": "Service", "status": "FAIL",
            "detail": f"The musegadget LaunchAgent is not running (launchctl exit {result.returncode}).",
            "hint": hint}


def check_developer_tools() -> CheckResult:
    """On macOS, pairing builds its Bluetooth helper app with the Xcode Command Line Tools."""
    try:
        found: bool = subprocess.run(["xcode-select", "-p"], capture_output=True, timeout=5,
                                     check=False).returncode == 0
    except (OSError, subprocess.TimeoutExpired):
        found = False
    if found:
        return {"name": "Bluetooth", "status": "OK", "detail": "The Xcode Command Line Tools are installed.",
                "hint": "Pairing builds its Bluetooth helper with them; macOS asks once to allow Muse Gadget."}
    return {"name": "Bluetooth", "status": "WARN", "detail": "The Xcode Command Line Tools are missing.",
            "hint": "Pairing needs them: run xcode-select --install. An already-paired Mac can still connect."}


def check_network() -> CheckResult:
    """Use the setup TCP probe; this does not test TLS, credentials, or a VM session."""
    proxy: str | None = network.api_proxy()
    if proxy is not None:
        return _check_network_through(proxy)
    if network.is_online(timeout=5.0):
        return {"name": "Muse API TCP", "status": "OK",
                "detail": f"{API_BASE} accepts a TCP connection on port 443.",
                "hint": "TLS, token validity, and the Muse VM connection are not tested."}
    return {"name": "Muse API TCP", "status": "FAIL",
            "detail": f"Could not connect to {API_BASE} on port 443.",
            "hint": "Check DNS, internet access, and outbound HTTPS firewall rules."}


def _check_network_through(proxy: str) -> CheckResult:
    """The setup probe through the configured proxy, which is shown without credentials."""
    shown: str = network.proxy_display(proxy)
    if not network.proxy_supported(proxy):
        return {"name": "Muse API TCP", "status": "FAIL",
                "detail": f"The proxy {shown} is not an http:// proxy.",
                "hint": "musegadget supports HTTP CONNECT proxies only; set https_proxy to an http:// URL."}
    if network.is_online(timeout=5.0):
        return {"name": "Muse API TCP", "status": "OK",
                "detail": f"{API_BASE} is reachable on port 443 through the proxy {shown}.",
                "hint": "TLS, token validity, and the Muse VM connection are not tested."}
    return {"name": "Muse API TCP", "status": "FAIL",
            "detail": f"Could not reach {API_BASE} on port 443 through the proxy {shown}.",
            "hint": "Check the proxy address, its port and credentials, and that it allows CONNECT to port 443."}


def _sentence(text: str) -> str:
    return text[:1].upper() + text[1:]


def check_trust_store() -> CheckResult:
    """Check the system trust store, which musegadget won't use while it holds a compromised root."""
    problem: str | None = tls.trust_store_problem()
    if problem is not None:
        return {"name": "Root CAs", "status": "FAIL",
                "detail": f"{_sentence(problem)}, so musegadget won't connect.",
                "hint": f"{_sentence(tls.FIX)}."}
    warning: str | None = tls.trust_store_warning()
    if warning is not None:
        return {"name": "Root CAs", "status": "WARN",
                "detail": f"{_sentence(warning)}. musegadget still connects.",
                "hint": f"{_sentence(tls.RETIRED_FIX)}."}
    return {"name": "Root CAs", "status": "OK",
            "detail": "The system trust store has none of the distrusted root CAs.",
            "hint": "Keep the ca-certificates package up to date."}


def run_checks() -> tuple[CheckResult, ...]:
    """Collect independent checks, leaving device files and services unchanged."""
    system: str = platform.system()
    if system not in ("Linux", "Darwin"):
        return ({"name": "Platform", "status": "FAIL", "detail": "Doctor requires Linux or macOS.",
                 "hint": "Run musegadget doctor on the gadget itself."},)
    directory: Path = config.state_dir()
    if system == "Darwin":
        return (check_pairing(directory), check_sdk_token(directory), check_launch_agent(),
                check_developer_tools(), check_network(), check_trust_store())
    return (check_pairing(directory), check_sdk_token(directory), check_service(),
            check_bluetooth(), check_network(), check_trust_store())


def format_check(result: CheckResult) -> str:
    """Render one check using only diagnostic details, never raw command output or tokens."""
    return f"[{result['status']}] {result['name']}: {result['detail']}\n  {result['hint']}"
