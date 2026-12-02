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

"""FreeBSD GATT peripheral for Muse Gadget setup.

FreeBSD has no BlueZ. This backend splits the work along the seam the
kernel offers: a raw HCI socket (``ng_btsocket``) drives the controller —
reset, unit init, event masks, the LE advertising commands — while the
ATT conversation itself runs over a kernel L2CAP socket bound to the ATT
fixed channel, so the kernel owns the connection, the L2CAP framing and
the data path. Serving a fixed channel from a socket needs the kernel's
L2CA fixed-channel indication (``NGM_L2CAP_L2CA_FIXED_IND``); on a stock
kernel the listener still binds, but no connection is ever delivered.

The HCI socket ritual follows hccontrol: bind to the HCI node, connect,
then set the receive filter — a raw socket hears nothing until its filter
admits packets. The L2CAP bind needs a ``sockaddr_l2cap`` carrying the
channel id and address type, which Python's socket module cannot express
on FreeBSD, so the bind goes through libc directly (see
``_bind_fixed_channel``); listen/accept/recv/send are Python's own.
Sending HCI commands needs root, which the setup process already has;
the service drops privileges per command, not for its own work.

``run`` blocks on the calling thread; ``send_packets`` is called from
another thread and paces notifications, as with the BlueZ backend.
"""

from __future__ import annotations

import ctypes
import logging
import os
import select
import signal
import socket
import struct
import subprocess
import threading
import time
import uuid as uuid_mod
from typing import Callable

from musegadget.ble_framing import CHUNK_STAGGER_S

log = logging.getLogger(__name__)

SERVICE_UUID = "7fdd3d1c-38ea-46cf-8b46-314ecf5f240c"
RX_UUID = "4d593029-28a2-4a6e-a1f0-3c2d5e8f9b01"
TX_UUID = "d75dc4ca-7b2b-4e9c-8f0a-1d2e3f4a5b6c"

# Manufacturer data the apps read as the device's paired flag. 0xFFFF is the
# unassigned company id; the value is informational, not authenticated.
PAIRED_FLAG_COMPANY_ID = 0xFFFF

# The MTU offered in the ATT exchange, mirroring the ExchangeMTU the BlueZ
# backend's installer configures. Framing caps packets well below it.
SERVER_MTU = 256
DEFAULT_MTU = 23

# Raw HCI socket options (netgraph/bluetooth/include/ng_btsocket.h). The
# filter is 16 bytes on FreeBSD 15 — getsockopt is the oracle; the header's
# bit_decl arithmetic suggests 12, which setsockopt rejects.
_SOL_HCI_RAW = 0x0802
_SO_HCI_RAW_FILTER = 1
_FILTER_ALL = b"\xff" * 16

_HCI_NODES = (b"ubt0hci", b"ubt1hci", b"ubt2hci", b"ubt3hci")

# ATT handles for the setup service, then the GAP service.
_H_SERVICE = 0x0001
_H_RX_DECL = 0x0002
_H_RX_VALUE = 0x0003
_H_TX_DECL = 0x0004
_H_TX_VALUE = 0x0005
_H_TX_CCCD = 0x0006
_H_GAP_SERVICE = 0x0007
_H_NAME_DECL = 0x0008
_H_NAME_VALUE = 0x0009

_CID_ATT = 0x0004

# sockaddr_l2cap as <bluetooth.h> lays it out: the kernel's fixed-channel
# bind path requires the full-size form (l2cap_len == sizeof(sockaddr_l2cap)
# == 14) with l2cap_cid and l2cap_bdaddr_type filled in.
_SOCKADDR_L2CAP_SIZE = 14
_BDADDR_LE_PUBLIC = 1

# ATT error codes.
_ERR_INVALID_HANDLE = 0x01
_ERR_READ_NOT_PERMITTED = 0x02
_ERR_WRITE_NOT_PERMITTED = 0x03
_ERR_NOT_SUPPORTED = 0x06
_ERR_NOT_FOUND = 0x0A
_ERR_INVALID_OFFSET = 0x0D
_ERR_UNSUPPORTED_GROUP = 0x10


def _u16(value: int) -> bytes:
    return struct.pack("<H", value)


def _uuid_le(text: str) -> bytes:
    # ATT carries 128-bit UUIDs as a full little-endian reversal of the
    # canonical byte order. (UUID.bytes_le is the GUID field-wise layout,
    # which is not the same thing.)
    return uuid_mod.UUID(text).bytes[::-1]


def _decl(props: int, value_handle: int, uuid_bytes: bytes) -> bytes:
    return bytes([props]) + _u16(value_handle) + uuid_bytes


def _bind_fixed_channel(sock: socket.socket, bdaddr: bytes, cid: int, bdaddr_type: int) -> None:
    """bind() a full sockaddr_l2cap — Python's own bind cannot express one.

    CPython parses Bluetooth addresses as (address, psm) pairs and zeroes
    the rest of the struct; the kernel's fixed-channel path keys on
    l2cap_cid and l2cap_bdaddr_type, so pack the struct by hand and call
    libc's bind on the socket's descriptor. bdaddr is in controller byte
    order, exactly as Read BD_ADDR returns it and the struct stores it.
    """
    addr = ctypes.create_string_buffer(_SOCKADDR_L2CAP_SIZE)
    struct.pack_into("<BBH", addr, 0, _SOCKADDR_L2CAP_SIZE, socket.AF_BLUETOOTH, 0)
    ctypes.memmove(ctypes.byref(addr, 4), bdaddr, 6)
    struct.pack_into("<HB", addr, 10, cid, bdaddr_type)
    libc = ctypes.CDLL("libc.so.7", use_errno=True)
    if libc.bind(sock.fileno(), addr, _SOCKADDR_L2CAP_SIZE) != 0:
        err = ctypes.get_errno()
        raise OSError(err, os.strerror(err))


class BleServer:
    """Owns the controller while setup is open; implements the setup Transport."""

    def __init__(
        self,
        local_name: str,
        on_write: Callable[[bytes], None],
        on_disconnect: Callable[[], None],
    ) -> None:
        self._local_name = local_name
        self._on_write = on_write
        self._on_disconnect = on_disconnect
        self._mtu = DEFAULT_MTU
        self._lock = threading.Lock()
        self._send_lock = threading.Lock()
        self._sock: socket.socket | None = None
        self._listener: socket.socket | None = None
        self._att_sock: socket.socket | None = None
        self._node: bytes | None = None
        self._bdaddr: bytes | None = None  # controller byte order, as the struct stores it
        self._stopped = False
        self._conn_handle: int | None = None
        self._cccd = 0
        self._tx_value = b""
        name = local_name.encode()
        self._attrs: dict[int, tuple[bytes, bytes | None]] = {
            _H_SERVICE: (_u16(0x2800), _uuid_le(SERVICE_UUID)),
            _H_RX_DECL: (_u16(0x2803), _decl(0x0C, _H_RX_VALUE, _uuid_le(RX_UUID))),
            _H_RX_VALUE: (_uuid_le(RX_UUID), None),  # write-only
            _H_TX_DECL: (_u16(0x2803), _decl(0x12, _H_TX_VALUE, _uuid_le(TX_UUID))),
            _H_TX_VALUE: (_uuid_le(TX_UUID), b""),  # value is the last notification
            _H_TX_CCCD: (_u16(0x2902), b"\x00\x00"),
            _H_GAP_SERVICE: (_u16(0x2800), _u16(0x1800)),
            _H_NAME_DECL: (_u16(0x2803), _decl(0x02, _H_NAME_VALUE, _u16(0x2A00))),
            _H_NAME_VALUE: (_u16(0x2A00), name),
        }
        self._groups = [
            (_H_SERVICE, _H_TX_CCCD, _uuid_le(SERVICE_UUID)),
            (_H_GAP_SERVICE, _H_NAME_VALUE, _u16(0x1800)),
        ]
        self._characteristics = [
            (_H_RX_DECL, 0x0C, _H_RX_VALUE, _uuid_le(RX_UUID)),
            (_H_TX_DECL, 0x12, _H_TX_VALUE, _uuid_le(TX_UUID)),
            (_H_NAME_DECL, 0x02, _H_NAME_VALUE, _u16(0x2A00)),
        ]

    # -- Transport --------------------------------------------------------------

    def mtu(self) -> int:
        with self._lock:
            return self._mtu

    def send_packets(self, packets: list[bytes]) -> None:
        for i, packet in enumerate(packets):
            if i:
                time.sleep(CHUNK_STAGGER_S)
            with self._lock:
                self._tx_value = packet
                subscribed = bool(self._cccd & 0x0001)
                connected = self._att_sock is not None
            if connected and subscribed:
                self._send_att(b"\x1b" + _u16(_H_TX_VALUE) + packet)

    def disconnect(self, delay: float) -> None:
        timer = threading.Timer(delay, self._disconnect_now)
        timer.daemon = True
        timer.start()

    # -- Lifecycle --------------------------------------------------------------

    def run(self) -> None:
        """Start advertising and serve until :meth:`stop`. Blocks."""
        self._stopped = False
        self._install_signal_handlers()
        try:
            self._open_socket()
            self._start_controller()
            log.info("advertising as %s", self._local_name)
            pump = threading.Thread(target=self._pump_events, daemon=True)
            pump.start()
            self._accept_loop()
        finally:
            self._teardown()
            self._restore_signal_handlers()

    def stop(self) -> None:
        self._stopped = True
        # The HCI socket stays open for run()'s teardown, which turns
        # advertising off through it; the event pump sees the flag within
        # its 0.5 s receive timeout.
        for attr in ("_att_sock", "_listener"):
            sock = getattr(self, attr)
            setattr(self, attr, None)
            if sock is not None:
                try:
                    sock.shutdown(socket.SHUT_RDWR)  # wakes a blocked recv/accept
                except OSError:
                    pass
                try:
                    sock.close()
                except OSError:
                    pass

    # -- Socket and controller setup ---------------------------------------------

    def _open_socket(self) -> None:
        last_err: OSError | None = None
        for node in _HCI_NODES:
            sock = socket.socket(socket.AF_BLUETOOTH, socket.SOCK_RAW, socket.BTPROTO_HCI)
            try:
                sock.bind(node)
                sock.connect(node)
                sock.setsockopt(_SOL_HCI_RAW, _SO_HCI_RAW_FILTER, _FILTER_ALL)
            except OSError as err:
                last_err = err
                sock.close()
                continue
            sock.settimeout(0.5)
            self._sock = sock
            self._node = node
            log.info("HCI socket on %s", node.decode())
            return
        raise RuntimeError(f"no HCI node found: {last_err}")

    def _start_controller(self) -> None:
        self._cmd_wait(0x0C03)  # HCI Reset: a known state to build on
        self._init_unit()
        # A reset controller drops the LE Meta event from its default event
        # mask, and ng_hci never sets masks itself: without these two
        # commands the controller connects happily and reports nothing.
        for opcode in (0x0C01, 0x2001):  # Set Event Mask, LE Set Event Mask
            status, _ = self._cmd_wait(opcode, b"\xff" * 8)
            if status != 0:
                log.warning("event mask %#06x refused: status %d", opcode, status)
        status, ret = self._cmd_wait(0x1009)  # Read BD_ADDR
        if status == 0 and len(ret) >= 6:
            self._bdaddr = bytes(ret[:6])
            log.info("BD_ADDR %s", ":".join(f"{b:02x}" for b in reversed(ret[:6])))
        # ADV_IND at 100 ms on all three channels, public address, no filter.
        params = (
            struct.pack("<HHBB", 0x00A0, 0x00A0, 0x00, 0x00)
            + b"\x00"  # peer address type
            + bytes(6)  # peer address (unused for ADV_IND)
            + bytes([0x07, 0x00])  # channel map, filter policy
        )
        self._cmd_wait(0x2006, params)  # LE Set Advertising Parameters
        uuid_le = _uuid_le(SERVICE_UUID)
        adv = bytes([0x02, 0x01, 0x06, 0x11, 0x07]) + uuid_le
        self._cmd_wait(0x2008, bytes([len(adv)]) + adv + bytes(31 - len(adv)))
        name = self._local_name.encode()
        scan = (
            bytes([len(name) + 1, 0x09]) + name
            + bytes([0x04, 0xFF, PAIRED_FLAG_COMPANY_ID & 0xFF, PAIRED_FLAG_COMPANY_ID >> 8, 0x00])
        )
        self._cmd_wait(0x2009, bytes([len(scan)]) + scan + bytes(31 - len(scan)))
        status, _ = self._cmd_wait(0x200A, b"\x01")  # LE Set Advertise Enable
        if status != 0:
            raise RuntimeError(f"LE Set Advertise Enable failed: status {status}")
        self._open_listener()

    def _init_unit(self) -> None:
        """Ask ng_hci to initialize the unit (NGM_HCI_NODE_INIT).

        The reset above clears the unit's initialized flag, and an
        uninitialized unit silently drops the ACL forwarding that carries
        accepted connections up to L2CAP. There is no HCI command for
        this; hccontrol sends the netgraph control message, so shell out
        to it — it is part of the base system.
        """
        node = (self._node or b"ubt0hci").decode()
        try:
            proc = subprocess.run(
                ["hccontrol", "-n", node, "initialize"],
                capture_output=True, timeout=15, check=False,
            )
        except (OSError, subprocess.TimeoutExpired) as err:
            raise RuntimeError(f"hccontrol initialize failed to run: {err}") from err
        if proc.returncode != 0:
            raise RuntimeError(
                "hccontrol initialize failed: "
                + proc.stderr.decode(errors="replace").strip()
            )

    def _open_listener(self) -> None:
        if self._bdaddr is None:
            raise RuntimeError("no BD_ADDR: cannot bind the ATT listener")
        listener = socket.socket(
            socket.AF_BLUETOOTH, socket.SOCK_SEQPACKET, socket.BTPROTO_L2CAP
        )
        try:
            _bind_fixed_channel(listener, self._bdaddr, _CID_ATT, _BDADDR_LE_PUBLIC)
            listener.listen(4)
        except OSError:
            listener.close()
            raise
        listener.settimeout(0.5)
        self._listener = listener
        log.info("ATT listener bound (cid %#06x)", _CID_ATT)

    def _teardown(self) -> None:
        for attr in ("_att_sock", "_listener"):
            extra = getattr(self, attr)
            setattr(self, attr, None)
            if extra is not None:
                try:
                    extra.close()
                except OSError:
                    pass
        sock = self._sock
        if sock is None:
            return
        # Sent before the socket is let go: _send_cmd sends through
        # self._sock, so setup never leaves the controller advertising.
        try:
            if self._conn_handle is not None:
                self._send_cmd(0x0406, _u16(self._conn_handle) + b"\x13")
            else:
                self._send_cmd(0x200A, b"\x00")
        except OSError:
            pass
        self._sock = None
        try:
            sock.close()
        except OSError:
            pass

    # -- Signals ------------------------------------------------------------------

    def _install_signal_handlers(self) -> None:
        self._saved_handlers = {}
        for signum in (signal.SIGTERM, signal.SIGINT):
            try:
                self._saved_handlers[signum] = signal.signal(signum, self._on_signal)
            except ValueError:
                pass  # not the main thread; the caller owns signals

    def _restore_signal_handlers(self) -> None:
        for signum, handler in getattr(self, "_saved_handlers", {}).items():
            try:
                signal.signal(signum, handler)
            except ValueError:
                pass

    def _on_signal(self, signum, frame) -> None:
        self._stopped = True

    # -- HCI plumbing ---------------------------------------------------------------

    def _send_raw(self, packet: bytes) -> None:
        sock = self._sock
        if sock is None:
            return
        with self._send_lock:
            sock.send(packet)

    def _send_cmd(self, opcode: int, params: bytes = b"") -> None:
        self._send_raw(bytes([0x01, opcode & 0xFF, (opcode >> 8) & 0xFF, len(params)]) + params)

    def _cmd_wait(self, opcode: int, params: bytes = b"", timeout: float = 5.0) -> tuple[int, bytes]:
        """Send a command and pump the socket until its Command Complete.

        Startup only: no connection exists yet, so any other packet is
        dropped. Returns (status, return parameters after the status byte).
        """
        sock = self._sock
        assert sock is not None
        self._send_cmd(opcode, params)
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                data = sock.recv(512)
            except socket.timeout:
                continue
            if len(data) >= 7 and data[0] == 0x04 and data[1] == 0x0E:
                if data[4] == (opcode & 0xFF) and data[5] == ((opcode >> 8) & 0xFF):
                    return data[6], data[7:]
            elif len(data) >= 6 and data[0] == 0x04 and data[1] == 0x0F:
                if data[5] == (opcode & 0xFF) and data[6] == ((opcode >> 8) & 0xFF):
                    return data[3], b""
        raise TimeoutError(f"no Command Complete for opcode {opcode:#06x}")

    def _pump_events(self) -> None:
        """Watch the raw HCI socket for connection bookkeeping only.

        The kernel delivers ATT itself over the L2CAP socket; the pump
        exists so _disconnect_now knows the connection handle, and so
        command failures land in the log. Disconnect bookkeeping belongs
        to the ATT socket's EOF, not to Disconnect Complete.
        """
        sock = self._sock
        assert sock is not None
        while not self._stopped:
            try:
                data = sock.recv(512)
            except socket.timeout:
                continue
            except OSError:
                break  # socket closed by stop()
            if not data:
                continue
            log.debug("HCI packet: %s", data[:24].hex())
            if data[0] == 0x04 and len(data) >= 3:
                self._on_event(data[1], data[3:3 + data[2]])
            # 0x02 packets are ACL copies the kernel also delivers over
            # the L2CAP socket; 0x01 packets are our own commands echoed
            # by the filter. Both are ignored here.

    def _accept_loop(self) -> None:
        listener = self._listener
        assert listener is not None
        while not self._stopped:
            try:
                conn, _peer = listener.accept()
            except socket.timeout:
                continue
            except OSError:
                break  # listener closed by stop()
            self._serve_conn(conn)

    def _serve_conn(self, conn: socket.socket) -> None:
        with self._lock:
            self._att_sock = conn
            self._mtu = DEFAULT_MTU
            self._cccd = 0
            self._tx_value = b""
        log.info("client connected")
        try:
            while not self._stopped:
                # Wait in short steps, so a signal (which only sets the flag)
                # ends setup even while a connected phone sends nothing. The
                # socket itself stays blocking for sends.
                try:
                    readable, _, _ = select.select([conn], [], [], 0.5)
                    if not readable:
                        continue
                    pdu = conn.recv(512)
                except OSError:
                    break
                if not pdu:
                    break  # the link is down; the socket is the signal
                self._on_att(pdu)
        finally:
            with self._lock:
                if self._att_sock is conn:
                    self._att_sock = None
                self._mtu = DEFAULT_MTU
                self._cccd = 0
            try:
                conn.close()
            except OSError:
                pass
            log.info("client disconnected")
            self._on_disconnect()
            if not self._stopped:
                try:
                    self._send_cmd(0x200A, b"\x01")  # advertise again
                except OSError:
                    pass

    def _on_event(self, code: int, params: bytes) -> None:
        if code == 0x3E and params:  # LE Meta
            subevent = params[0]
            if subevent in (0x01, 0x0A) and len(params) >= 4:  # Connection Complete
                # Layout: subevent, status, handle(2), role, ... — the
                # enhanced form (0x0A) shares this prefix.
                status = params[1]
                handle = struct.unpack_from("<H", params, 2)[0]
                if status == 0:
                    with self._lock:
                        self._conn_handle = handle
                    log.info("link up (handle %#x)", handle)
                else:
                    log.warning("connection failed: status %d", status)
                    self._send_cmd(0x200A, b"\x01")
            elif subevent == 0x07:  # Data Length Change
                log.debug("LE data length change")
        elif code == 0x05 and len(params) >= 4:  # Disconnect Complete
            handle = struct.unpack_from("<H", params, 1)[0]
            with self._lock:
                if handle == self._conn_handle:
                    self._conn_handle = None
            # The ATT socket's EOF owns the disconnect callback and the
            # return to advertising; this only retires the handle.
        elif code == 0x0E and len(params) >= 3:  # Command Complete (async commands)
            opcode = struct.unpack_from("<H", params, 1)[0]
            status = params[3] if len(params) > 3 else 0
            if status:
                log.warning("command %#06x completed with status %d", opcode, status)
        elif code == 0x0F and len(params) >= 2:  # Command Status
            if params[0]:
                log.warning("command status %d", params[0])

    def _disconnect_now(self) -> None:
        with self._lock:
            handle = self._conn_handle
        if handle is not None:
            try:
                self._send_cmd(0x0406, _u16(handle) + b"\x13")
            except OSError as err:
                log.warning("disconnect failed: %s", err)

    # -- ATT transport -------------------------------------------------------------

    def _send_att(self, pdu: bytes) -> None:
        # The kernel frames the PDU on the ATT fixed channel; the socket
        # is the whole transport. (The LE signaling channel has no socket
        # path — the kernel serves ATT and SMP fixed channels only — so a
        # central's connection-parameter requests go unanswered and the
        # connection keeps the controller's default parameters.)
        with self._lock:
            conn = self._att_sock
        if conn is None:
            return
        with self._send_lock:
            try:
                conn.send(pdu)
            except OSError as err:
                log.warning("ATT send failed: %s", err)

    # -- ATT --------------------------------------------------------------------------

    def _att_error(self, req_opcode: int, att_handle: int, code: int) -> None:
        self._send_att(bytes([0x01, req_opcode]) + _u16(att_handle) + bytes([code]))

    def _read_value(self, att_handle: int) -> bytes | None:
        """The current value of a readable attribute, or None if not readable."""
        if att_handle == _H_TX_VALUE:
            with self._lock:
                return self._tx_value
        if att_handle == _H_TX_CCCD:
            with self._lock:
                return _u16(self._cccd)
        attr = self._attrs.get(att_handle)
        if attr is None or attr[1] is None:
            return None
        return attr[1]

    def _on_att(self, pdu: bytes) -> None:
        if not pdu:
            return
        op = pdu[0]
        try:
            if op == 0x02:  # Exchange MTU Request
                client_mtu = struct.unpack_from("<H", pdu, 1)[0] if len(pdu) >= 3 else DEFAULT_MTU
                with self._lock:
                    self._mtu = max(DEFAULT_MTU, min(client_mtu, SERVER_MTU))
                    mtu = self._mtu
                log.info("ATT MTU %d", mtu)
                self._send_att(b"\x03" + _u16(SERVER_MTU))
            elif op == 0x04:  # Find Information Request
                self._att_find_info(pdu)
            elif op == 0x06:  # Find By Type Value Request
                self._att_find_by_type_value(pdu)
            elif op == 0x08:  # Read By Type Request
                self._att_read_by_type(pdu)
            elif op == 0x0A:  # Read Request
                att_handle = struct.unpack_from("<H", pdu, 1)[0]
                value = self._read_value(att_handle)
                if value is None:
                    code = _ERR_INVALID_HANDLE if att_handle not in self._attrs else _ERR_READ_NOT_PERMITTED
                    self._att_error(op, att_handle, code)
                else:
                    self._send_att(b"\x0b" + value)
            elif op == 0x0C:  # Read Blob Request
                att_handle, offset = struct.unpack_from("<HH", pdu, 1)
                value = self._read_value(att_handle)
                if value is None:
                    code = _ERR_INVALID_HANDLE if att_handle not in self._attrs else _ERR_READ_NOT_PERMITTED
                    self._att_error(op, att_handle, code)
                elif offset > len(value):
                    self._att_error(op, att_handle, _ERR_INVALID_OFFSET)
                else:
                    self._send_att(b"\x0d" + value[offset:])
            elif op == 0x10:  # Read By Group Type Request
                self._att_read_by_group_type(pdu)
            elif op == 0x12:  # Write Request
                att_handle = struct.unpack_from("<H", pdu, 1)[0]
                if self._write_value(att_handle, pdu[3:]):
                    self._send_att(b"\x13")
                else:
                    code = _ERR_INVALID_HANDLE if att_handle not in self._attrs else _ERR_WRITE_NOT_PERMITTED
                    self._att_error(op, att_handle, code)
            elif op == 0x52:  # Write Command (no response, ever)
                att_handle = struct.unpack_from("<H", pdu, 1)[0]
                self._write_value(att_handle, pdu[3:])
            elif op in (0x16, 0x18):  # Prepare / Execute Write: not used by setup
                self._att_error(op, 0x0000, _ERR_NOT_SUPPORTED)
            elif op & 0x40:  # other commands: no response is permitted
                pass
            elif op in (0x01, 0x03, 0x05, 0x07, 0x09, 0x0B, 0x0D, 0x0F, 0x11, 0x13, 0x1E):
                pass  # a response (or notification confirmation): nothing to do
            else:
                self._att_error(op, 0x0000, _ERR_NOT_SUPPORTED)
        except (IndexError, struct.error):
            log.warning("malformed ATT PDU: %s", pdu.hex())

    def _write_value(self, att_handle: int, value: bytes) -> bool:
        if att_handle == _H_RX_VALUE:
            self._on_write(value)
            return True
        if att_handle == _H_TX_CCCD:
            if len(value) < 2:
                return False
            with self._lock:
                self._cccd = struct.unpack_from("<H", value, 0)[0] & 0x0003
                cccd = self._cccd
            log.info("client %s notifications", "subscribed to" if cccd & 1 else "unsubscribed from")
            return True
        return False

    def _att_find_info(self, pdu: bytes) -> None:
        start, end = struct.unpack_from("<HH", pdu, 1)
        entries = []
        for att_handle in sorted(self._attrs):
            if start <= att_handle <= end and len(self._attrs[att_handle][0]) == 2:
                entries.append(_u16(att_handle) + self._attrs[att_handle][0])
        if not entries:
            self._att_error(0x04, start, _ERR_NOT_FOUND)
            return
        mtu = self.mtu()
        body = b"".join(entries)
        body = body[: max(0, (mtu - 2) // 4) * 4]
        self._send_att(b"\x05\x01" + body)

    def _att_find_by_type_value(self, pdu: bytes) -> None:
        start, end = struct.unpack_from("<HH", pdu, 1)
        group_type = struct.unpack_from("<H", pdu, 5)[0] if len(pdu) >= 7 else 0
        wanted = pdu[7:]
        found = []
        if group_type == 0x2800:
            for g_start, g_end, g_uuid in self._groups:
                if start <= g_start <= end and g_uuid == wanted:
                    found.append(_u16(g_start) + _u16(g_end))
        if not found:
            self._att_error(0x06, start, _ERR_NOT_FOUND)
            return
        self._send_att(b"\x07" + b"".join(found))

    def _att_read_by_type(self, pdu: bytes) -> None:
        start, end = struct.unpack_from("<HH", pdu, 1)
        type_uuid = pdu[5:]
        items: list[bytes] = []
        if type_uuid == _u16(0x2803):  # characteristic declarations
            for decl_handle, props, value_handle, char_uuid in self._characteristics:
                if start <= decl_handle <= end:
                    items.append(_u16(decl_handle) + _decl(props, value_handle, char_uuid))
        elif type_uuid == _u16(0x2800):  # service declarations
            for att_handle in sorted(self._attrs):
                type_bytes, value = self._attrs[att_handle]
                if start <= att_handle <= end and type_bytes == _u16(0x2800) and value is not None:
                    items.append(_u16(att_handle) + value)
        else:  # a characteristic value read by its UUID
            for att_handle in sorted(self._attrs):
                type_bytes, _ = self._attrs[att_handle]
                if start <= att_handle <= end and type_bytes == type_uuid and att_handle != _H_RX_VALUE:
                    value = self._read_value(att_handle)
                    if value is not None:
                        items.append(_u16(att_handle) + value)
        if not items:
            self._att_error(0x08, start, _ERR_NOT_FOUND)
            return
        # One response carries one item size: keep items matching the first.
        size = len(items[0])
        body = b"".join(item for item in items if len(item) == size)
        mtu = self.mtu()
        body = body[: max(0, (mtu - 2) // size) * size]
        self._send_att(bytes([0x09, size]) + body)

    def _att_read_by_group_type(self, pdu: bytes) -> None:
        start, end = struct.unpack_from("<HH", pdu, 1)
        group_type = pdu[5:]
        if group_type != _u16(0x2800):
            self._att_error(0x10, start, _ERR_UNSUPPORTED_GROUP)
            return
        items = [
            _u16(g_start) + _u16(g_end) + g_uuid
            for g_start, g_end, g_uuid in self._groups
            if start <= g_start <= end
        ]
        if not items:
            self._att_error(0x10, start, _ERR_NOT_FOUND)
            return
        size = len(items[0])
        body = b"".join(item for item in items if len(item) == size)
        mtu = self.mtu()
        body = body[: max(0, (mtu - 2) // size) * size]
        self._send_att(bytes([0x11, size]) + body)
