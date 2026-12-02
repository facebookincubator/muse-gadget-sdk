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
                "hint": "Run sudo musegadget pair, then add the device in the Muse app."}
    except PermissionError:
        return {"name": "Pairing", "status": "FAIL", "detail": "Cannot read saved pairing.",
                "hint": "Run sudo musegadget doctor to read the root-owned state directory."}
    except ValueError:
        return {"name": "Pairing", "status": "FAIL", "detail": "Saved pairing is not valid JSON.",
                "hint": "Run sudo musegadget pair --force to pair again."}
    except OSError as exc:
        return {"name": "Pairing", "status": "FAIL",
                "detail": f"Cannot read saved pairing (OS error {exc.errno}).",
                "hint": f"Check the state directory: {directory}."}
    problem = config.pairing_problem(saved)
    if problem is not None:
        return {"name": "Pairing", "status": "FAIL", "detail": problem,
                "hint": "Run sudo musegadget pair --force to pair again."}
    return {"name": "Pairing", "status": "OK", "detail": "Device tokens are saved.",
            "hint": "This checks local structure, not whether Muse accepts the tokens."}


def check_sdk_token(directory: Path) -> CheckResult:
    """Reuse SDK token validation, checking file access before its optional-file reader."""
    if not os.environ.get(config.SDK_TOKEN_ENV):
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
                "hint": "Run bash install.sh --sdk-token TOKEN with a token from gadgets.muse.ai."}
    return {"name": "SDK token", "status": "OK", "detail": "SDK token format is valid.",
            "hint": "This does not check expiry or revocation online."}


# OpenRC keeps this file while it runs the system; the installer checks it too.
OPENRC_SOFTLEVEL = Path("/run/openrc/softlevel")


def check_service() -> CheckResult:
    """Inspect the installed service without starting or restarting it."""
    if platform.system() == "FreeBSD":
        return check_rcd_service()
    if OPENRC_SOFTLEVEL.exists():
        return check_openrc_service()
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


def check_rcd_service() -> CheckResult:
    """Inspect the installed rc.d service without starting or restarting it."""
    executable: str | None = shutil.which("service")
    if executable is None:
        return {"name": "Service", "status": "FAIL", "detail": "service is unavailable.",
                "hint": "Check the FreeBSD rc.d installation."}
    try:
        result: subprocess.CompletedProcess[str] = subprocess.run(
            [executable, "musegadget", "status"],
            capture_output=True, text=True, errors="replace", timeout=5, check=False,
        )
    except subprocess.TimeoutExpired:
        return {"name": "Service", "status": "FAIL", "detail": "service timed out after 5 seconds.",
                "hint": "Inspect service musegadget status."}
    except OSError as exc:
        return {"name": "Service", "status": "FAIL",
                "detail": f"Could not run service (OS error {exc.errno}).",
                "hint": "Inspect service musegadget status."}
    if result.returncode == 0:
        return {"name": "Service", "status": "OK", "detail": "The musegadget service is running.",
                "hint": "A running process does not confirm a connected Muse session."}
    return {"name": "Service", "status": "FAIL",
            "detail": f"The musegadget service is not running (service exit {result.returncode}).",
            "hint": "Inspect service musegadget status and tail -n 50 /var/log/musegadget.log."}


def check_bluetooth() -> CheckResult:
    """Check the default controller; Bluetooth is needed for pairing, not normal operation."""
    if platform.system() == "FreeBSD":
        return check_bluetooth_freebsd()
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


def check_bluetooth_freebsd() -> CheckResult:
    """Ask the first netgraph Bluetooth controller for its address."""
    executable: str | None = shutil.which("hccontrol")
    if executable is None:
        return {"name": "Bluetooth", "status": "WARN", "detail": "hccontrol is unavailable.",
                "hint": "Check the FreeBSD Bluetooth stack before pairing. An already-paired gadget can still connect."}
    try:
        result: subprocess.CompletedProcess[str] = subprocess.run(
            [executable, "-n", "ubt0hci", "read_bd_addr"],
            capture_output=True, text=True, errors="replace", timeout=5, check=False,
        )
    except subprocess.TimeoutExpired:
        return {"name": "Bluetooth", "status": "WARN",
                "detail": "hccontrol timed out after 5 seconds.",
                "hint": "Check service bluetooth status before pairing."}
    except OSError as exc:
        return {"name": "Bluetooth", "status": "WARN",
                "detail": f"Could not run hccontrol (OS error {exc.errno}).",
                "hint": "Check the FreeBSD Bluetooth stack before pairing."}
    if result.returncode == 0 and "BD_ADDR" in result.stdout:
        return {"name": "Bluetooth", "status": "OK", "detail": "Controller ubt0hci answers.",
                "hint": "Discovery is only open while musegadget pair is running."}
    return {"name": "Bluetooth", "status": "WARN",
            "detail": f"No answering Bluetooth controller found (hccontrol exit {result.returncode}).",
            "hint": "Check that a Bluetooth adapter is present and the stack is started before pairing; existing sessions use the network."}


def check_kernel_le_peripheral(directory: Path) -> CheckResult | None:
    """FreeBSD pairing needs the kernel's L2CA fixed-channel indication.

    There is no userland probe for it: the ATT listener binds fine on a
    stock kernel and connections are simply never delivered. A gadget
    that has already paired is the proof; an unpaired one gets the
    warning, because silence during pairing is the symptom.
    """
    if platform.system() != "FreeBSD":
        return None
    try:
        json.loads((directory / config.PAIRING_FILE).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {"name": "LE peripheral kernel support", "status": "WARN",
                "detail": "Pairing requires the out-of-tree ng_l2cap/ng_btsocket fixed-channel patch; it cannot be probed from userland.",
                "hint": "If musegadget pair advertises but no client ever connects, the running kernel lacks the patch."}
    return {"name": "LE peripheral kernel support", "status": "OK",
            "detail": "This gadget has paired, so the running kernel delivers LE connections.",
            "hint": "A kernel update without the patch will silently break re-pairing; normal operation uses the network."}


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
    if platform.system() not in ("Linux", "FreeBSD"):
        return ({"name": "Platform", "status": "FAIL", "detail": "Doctor requires Linux or FreeBSD.",
                 "hint": "Run sudo musegadget doctor on the gadget itself."},)
    directory: Path = config.state_dir()
    results: tuple[CheckResult, ...] = (check_pairing(directory), check_sdk_token(directory),
                                        check_service(), check_bluetooth(), check_network(),
                                        check_trust_store())
    kernel_le: CheckResult | None = check_kernel_le_peripheral(directory)
    if kernel_le is not None:
        results += (kernel_le,)
    return results


def format_check(result: CheckResult) -> str:
    """Render one check using only diagnostic details, never raw command output or tokens."""
    return f"[{result['status']}] {result['name']}: {result['detail']}\n  {result['hint']}"
