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

"""The FreeBSD setup peripheral's teardown, with fake sockets: no Bluetooth needed."""

from __future__ import annotations

import socket
import threading

import pytest

from musegadget import ble_server_freebsd

ADVERTISING_OFF = bytes([0x01, 0x0A, 0x20, 0x01, 0x00])  # LE Set Advertise Enable (0)


class FakeSocket:
    def __init__(self) -> None:
        self.sent: list[bytes] = []
        self.closed = False

    def send(self, data: bytes) -> int:
        if self.closed:
            raise OSError(9, "closed")
        self.sent.append(bytes(data))
        return len(data)

    def shutdown(self, how: int) -> None:
        pass

    def close(self) -> None:
        self.closed = True


def server_with_fakes() -> tuple[ble_server_freebsd.BleServer, FakeSocket]:
    server = ble_server_freebsd.BleServer("MuseGadgetABCDEF", on_write=lambda _: None,
                                          on_disconnect=lambda: None)
    hci = FakeSocket()
    server._sock = hci
    server._listener = FakeSocket()
    return server, hci


@pytest.mark.parametrize("stopped_by", ["window or pairing done", "signal"])
def test_setup_ending_turns_advertising_off(stopped_by: str) -> None:
    # BLE only advertises while musegadget pair runs: the window's timer and
    # a finished pairing call stop(), a signal only sets the flag, and
    # run() then tears down.
    server, hci = server_with_fakes()
    if stopped_by == "signal":
        server._on_signal(15, None)
    else:
        server.stop()
    server._teardown()
    assert hci.sent == [ADVERTISING_OFF]
    assert hci.closed and server._sock is None


def test_setup_ending_with_a_phone_connected_disconnects_it() -> None:
    server, hci = server_with_fakes()
    server._conn_handle = 0x0040
    server.stop()
    server._teardown()
    assert hci.sent == [bytes([0x01, 0x06, 0x04, 0x03, 0x40, 0x00, 0x13])]  # HCI Disconnect


def test_a_signal_ends_setup_while_a_connected_phone_is_silent() -> None:
    server = ble_server_freebsd.BleServer("MuseGadgetABCDEF", on_write=lambda _: None,
                                          on_disconnect=lambda: None)
    server._sock = FakeSocket()
    conn, phone = socket.socketpair()
    try:
        serving = threading.Thread(target=server._serve_conn, args=(conn,), daemon=True)
        serving.start()
        serving.join(0.3)
        assert serving.is_alive()  # waiting on the phone
        server._on_signal(15, None)  # SIGTERM only sets the flag
        serving.join(2)
        assert not serving.is_alive()
    finally:
        phone.close()
