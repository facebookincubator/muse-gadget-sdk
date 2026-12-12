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

"""Pair this device with the Muse app over Bluetooth and save the pairing."""

from __future__ import annotations

import enum
import logging
import threading
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Callable

from musegadget import __version__, config, identity, muse_api, network, tls
from musegadget.ble_setup import Credentials, ProvisionFailed, SetupController
from musegadget.pairing import PairingSession

log = logging.getLogger("musegadget")

SETUP_WINDOW_S = 600
BLE_SHUTDOWN_DELAY_S = 1.5
RFKILL_DIR = Path("/sys/class/rfkill")


class BluetoothUnavailable(RuntimeError):
    """Bluetooth can't be turned on for setup; the message says why and what to do."""


def bluetooth_block() -> str | None:
    """What to do about an rfkill block on Bluetooth (a hard block wins), or None. Only reads sysfs."""
    blocks = set()
    for entry in RFKILL_DIR.glob("*"):
        try:
            if (entry / "type").read_text().strip() == "bluetooth":
                blocks.update(kind for kind in ("hard", "soft") if (entry / kind).read_text().strip() == "1")
        except OSError:
            continue
    if "hard" in blocks:
        return "Bluetooth is turned off by a hardware switch (rfkill hard block): turn the switch on and pair again."
    if blocks:
        return "Bluetooth is turned off (rfkill soft block): run `sudo rfkill unblock bluetooth` and pair again."
    return None


class PairOutcome(enum.Enum):
    PAIRED = "paired"
    ALREADY_PAIRED = "already_paired"      # pass force=True to pair again
    INVALID_SDK_TOKEN = "invalid_sdk_token"
    WINDOW_CLOSED = "window_closed"        # the setup window ended without pairing


@dataclass(frozen=True)
class PairResult:
    outcome: PairOutcome
    sdk_token_problem: str | None = None  # why the SDK token was rejected, for INVALID_SDK_TOKEN


@dataclass(frozen=True)
class SetupWindow:
    """What the user needs once Bluetooth setup is open."""

    ble_name: str           # the device to choose in the Muse app
    timeout_s: int          # how long setup stays open
    has_sdk_token: bool     # False: the device pairs now, but gadgets without a token will stop pairing


class _SystemNetwork:
    is_online = staticmethod(network.is_online)
    current_connection_entry = staticmethod(network.current_connection_entry)


def _verify_and_save(credentials: Credentials, commit: Callable[[Callable[[], bool]], bool],
                     node_id: str, sdk_token: str | None = None) -> None:
    api_url = credentials.api_url if credentials.api_url.startswith("https://") else ""
    api_url_v2 = credentials.api_url_v2 if credentials.api_url_v2.startswith("https://") else ""
    vms, status = muse_api.fetch_vms_with_status(
        credentials.access_token, muse_api.api_root(api_url_v2),
    )
    if not vms:
        log.warning("device token check failed (HTTP %s, %d VMs)", status, len(vms))
        raise ProvisionFailed("auth_failed")

    record = {
        "access_token": credentials.access_token,
        "refresh_token": credentials.refresh_token,
        "token_type": "device",
        "username": credentials.username,
        "api_url": api_url,
        "api_url_v2": api_url_v2,
        "noise_host": credentials.noise_host,
        "access_token_saved_at": int(time.time()),
        # Muse records the SDK token only at pairing; see Service.
        "sdk_token_hint": config.sdk_token_hint(sdk_token),
        # The id device_info offered, which the tokens are for, in the same
        # write: the id in use until the next pairing (identity.py).
        "node_id": node_id,
    }
    preferred_vm_id = getattr(credentials, "preferred_vm_id", "")
    if preferred_vm_id:
        # The VM the Muse app was on during setup: Service connects to it
        # while fetch_vms lists it (service.select_vm).
        record["preferred_vm_id"] = preferred_vm_id

    def save() -> bool:
        config.save_pairing(record)   # the earlier owner's files go first, under the unpair's lock
        return True

    if not commit(save):
        raise ProvisionFailed("error_storage")


def pair(*, on_open: Callable[[SetupWindow], None], force: bool = False,
         timeout_s: int = SETUP_WINDOW_S) -> PairResult:
    """Open Bluetooth setup until the Muse app pairs this device or ``timeout_s`` passes.

    Reads the SDK token and the device identity from the state directory and
    saves the pairing on success. It prints nothing. ``on_open`` runs once
    setup is about to open, so the caller can tell the user what to do.
    Raises ``tls.TrustStoreError`` first if the system trust store isn't
    safe to use, since pairing checks the device token with the Muse API,
    and ``BluetoothUnavailable`` when Bluetooth is off or won't turn on.
    """
    tls.client_context()
    # BleServer needs D-Bus, which only a device that pairs has to install.
    from musegadget.ble_server import BleServer

    if config.load_json(config.PAIRING_FILE) and not force:
        return PairResult(PairOutcome.ALREADY_PAIRED)

    try:
        sdk_token = config.sdk_token()
    except ValueError as exc:
        return PairResult(PairOutcome.INVALID_SDK_TOKEN, sdk_token_problem=str(exc))
    block = bluetooth_block()
    if block:
        raise BluetoothUnavailable(block)
    ident = identity.load_or_create()
    pairing = PairingSession(
        node_id=ident.setup_node_id,
        device_id=ident.device_id,
        mac=ident.mac,
        firmware_version=__version__,
        sdk_token=sdk_token,
    )
    completed = threading.Event()
    controller: SetupController | None = None

    server = BleServer(
        ident.ble_name,
        on_write=lambda packet: controller.on_write(packet),
        on_disconnect=lambda: controller.on_disconnect(),
    )

    shutdown = threading.Timer(BLE_SHUTDOWN_DELAY_S, server.stop)   # time for the phone to read the last status
    shutdown.daemon = True

    def finish() -> None:
        if not completed.is_set():
            completed.set()
            shutdown.start()

    controller = SetupController(
        pairing=pairing,
        identity=ident,
        version=__version__,
        transport=server,
        network=_SystemNetwork(),
        provision=lambda credentials, commit: _verify_and_save(
            credentials, commit, ident.setup_node_id, sdk_token),
        on_complete=finish,
    )
    window = threading.Timer(timeout_s, server.stop)
    window.daemon = True

    on_open(SetupWindow(ident.ble_name, timeout_s, has_sdk_token=bool(sdk_token)))
    controller.start()
    window.start()
    try:
        server.run()
    except KeyboardInterrupt:
        pass
    finally:
        window.cancel()
        controller.stop()
        shutdown.cancel()   # setup ended first (window, Ctrl-C): it never fires later

    return PairResult(PairOutcome.PAIRED if completed.is_set() else PairOutcome.WINDOW_CLOSED)
