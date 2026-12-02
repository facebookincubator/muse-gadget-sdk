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

"""Platform dispatch for the BLE setup peripheral.

Linux serves setup through BlueZ over D-Bus (``ble_server_bluez``). FreeBSD
has no BlueZ; its backend (``ble_server_freebsd``) speaks raw HCI over the
kernel Bluetooth socket instead. Both expose the same ``BleServer`` seam
that ``pair`` and the setup controller use.
"""

from __future__ import annotations

import sys

if sys.platform.startswith("freebsd"):
    from musegadget.ble_server_freebsd import BleServer
else:
    from musegadget.ble_server_bluez import BleServer

__all__ = ["BleServer"]
