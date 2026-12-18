#!/usr/bin/env python3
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

"""Finds a board's serial port by the USB device behind it.

  tools/muse/ports.py BOARD [SERIAL]    prints BOARD's port
  tools/muse/ports.py --list            lists the boards on USB

Port names follow the USB hub position and change when boards are re-cabled,
so boards are found by the USB device carrying their console instead. Several
boards of one kind are told apart by the device's USB serial number, which on
Espressif's own USB Serial/JTAG is the ESP's MAC. BOARD is tools/muse/board.sh's
name. Listing ports doesn't open them, so no board is reset.
"""

import sys

USJ = (0x303A, 0x1001)      # the chip's own USB Serial/JTAG
CH342 = (0x1A86, 0x55D2)    # WCH dual UART bridge: two ports per device
CH9102 = (0x1A86, 0x55D4)   # WCH single UART bridge
CH340 = (0x1A86, 0x7522)    # WCH CH340K bridge on the CrowPanel (other CH340s are 0x7523)
CH340_7523 = (0x1A86, 0x7523)  # WCH CH340 bridge on the WeatherXM WG1200
CH343 = (0x1A86, 0x55D3)    # WCH single UART bridge on the Waveshare 7-inch, 1.28-inch and P4 3.5 LCDs
CP210X = (0x10C4, 0xEA60)   # Silicon Labs CP2104 bridge


def _usbs(usb):
    """The board.sh name maps to one USB device, or several (the Core2 shipped
    with a CP2104 or a CH9102F bridge). A device is a (vid, pid) pair; several
    is a tuple of pairs."""
    if isinstance(usb, tuple) and usb and isinstance(usb[0], tuple):
        return usb
    return (usb,)


# board.sh's name -> the USB device carrying its console.
USB = {
    "k10": USJ,
    "s3": USJ,
    "s3-gadget": USJ,
    "s3-video": USJ,
    "s3n": USJ,
    "s3-18": USJ,
    "s3-216": USJ,
    "s3-206": USJ,
    "rlcd42": USJ,
    "185b": USJ,
    "185c": USJ,
    "143c": USJ,
    "143": USJ,
    "lilygo175": USJ,
    "tembed-cc1101": USJ,
    "146": USJ,
    "aipi": USJ,
    "l2": USJ,
    "atk-box": USJ,
    "atk-box2": USJ,
    "box3": USJ,
    "ostb-echoear-2st": USJ,
    "esp-vocat-1.2": USJ,
    "echoear": USJ,
    "c6": USJ,
    "c6-206": USJ,
    "c6ble": USJ,
    "sticks3": USJ,
    "cardputer-adv": USJ,
    "cardputer-v11": USJ,
    # Stock AtomS3 UiFlow firmware enumerates as 303a:8120; ESP-IDF firmware
    # uses the chip's USB Serial/JTAG interface (303a:1001).
    "atoms3": (USJ, (0x303A, 0x8120)),
    "stopwatch": USJ,
    "triviapod": USJ,
    "stopwatch-video": USJ,
    "xiao147": USJ,
    "xiao-amoled-205": USJ,
    "xiao-amoled-175": USJ,
    "xiao-amoled-216": USJ,
    "cores3": USJ,
    "cores3lite": USJ,
    "stackchan": USJ,
    "crowpanel-43": CH340,
    "fnk0104b": USJ,
    "jc3248w535": USJ,
    "lcd7": CH343,
    "lcd128": CH343,
    "lcd349": USJ,
    "spotpear": USJ,
    "vn183": USJ,
    "ai-passport": USJ,
    "p4lcd35": CH343,
    "p4lcd43": CH343,
    "rorolee": USJ,
    "smartring-plus": USJ,
    "lcd19": USJ,
    "s3lcd35": USJ,
    "wg1200": (USJ, CH340_7523),   # onboard USB 2.0 hub exposes both USB Serial/JTAG and CH340
    "watcher": CH342,   # the ESP32-S3 on the second port; the Himax camera chip is on the first
    "watcher-gadget": CH342,
    "watcher-video": CH342,
    "plus2": CH9102,
    "core2": (CP210X, CH9102),
    "opengnd-sku01": USJ,
}
# Boards whose console takes Muse's serial commands (tools/muse/chat.py). The
# Watcher reads them on its CH342 port with MUSE_CONSOLE_UART.
COMMANDS = ("k10", "s3", "s3-gadget", "s3-video", "s3n", "s3-18", "s3-216", "s3-206", "rlcd42", "185b", "185c", "143c", "143", "146", "lilygo175", "tembed-cc1101", "aipi", "atk-box", "atk-box2", "box3", "c6", "c6-206", "c6ble", "sticks3", "watcher", "watcher-gadget", "watcher-video", "plus2", "cardputer-adv", "cardputer-v11", "atoms3", "stopwatch", "stopwatch-video", "triviapod", "l2", "xiao147", "xiao-amoled-205", "xiao-amoled-175", "xiao-amoled-216", "cores3", "cores3lite", "stackchan", "crowpanel-43", "core2", "fnk0104b", "jc3248w535", "lcd7", "lcd128", "lcd349", "spotpear", "vn183", "ai-passport", "ostb-echoear-2st", "esp-vocat-1.2", "echoear", "p4lcd35", "p4lcd43", "rorolee", "lcd19", "smartring-plus", "s3lcd35", "wg1200", "opengnd-sku01")
# Bridges that drop bytes when a whole packet arrives at once, so writes to them
# go 64 bytes at a time at the line rate (paced_esptool.py, chat.Board.write).
PACED = (CH342,)
# Boards whose onboard USB hub exposes every bridge in USB[board] at once:
# ports behind one hub are one board, and of those the first kind is used (USB
# Serial/JTAG carries the chip's MAC). Its USB devices are shared with other
# boards, so with candidates behind more than one hub nothing is guessed.
ONBOARD_HUB = ("wg1200",)
KINDS = {USJ: "Espressif USB Serial/JTAG", CH342: "CH342 bridge", CH9102: "CH9102 bridge", CH343: "CH343 bridge",
         CH340: "CH340 bridge", CH340_7523: "CH340 bridge", CP210X: "CP2104 bridge",
         (0x303A, 0x8120): "AtomS3 USB CDC"}


class NotFound(Exception):
    """No one port fits; str() says what was found."""


def comports():
    from serial.tools import list_ports

    return list_ports.comports()


def devices(usb, ports=None):
    """One port per attached USB device of this kind: a two-port bridge's second."""
    kinds = _usbs(usb)
    found = {}
    for p in sorted(comports() if ports is None else ports, key=lambda p: p.device):
        if (p.vid, p.pid) in kinds:
            found[p.serial_number or p.device] = p
    return list(found.values())


def _hub(port):
    """The USB hub PORT's device hangs off ("1-4.3" for "1-4.3.2:1.0"), or None
    when that isn't known or it's on a root port."""
    path = (getattr(port, "location", None) or "").split(":", 1)[0]
    return path.rsplit(".", 1)[0] if "." in path else None


def _onboard_hub_port(board, usb, ports):
    """The port of the one board behind an onboard hub, or NotFound."""
    kinds = _usbs(usb)
    cands = [p for kind_usb in kinds for p in devices(kind_usb, ports)]
    hubs = {}
    for p in cands:
        hubs.setdefault(_hub(p) or p.device, []).append(p)
    if not cands:
        kind = " / ".join(KINDS[u] for u in kinds)
        raise NotFound(f"No {board} board on USB (no {kind}).")
    group = next(iter(hubs.values()))
    if len(hubs) > 1 or len(group) != len({(p.vid, p.pid) for p in group}):
        listed = ", ".join(f"{p.device} ({p.serial_number})" for p in cands)
        raise NotFound(f"More than one board on USB could be the {board}: {listed}. Pass the {board}'s port.")
    return min(group, key=lambda p: kinds.index((p.vid, p.pid))).device


def find(board, serial=None, ports=None):
    """BOARD's port, or NotFound. SERIAL picks one of several (or is a port)."""
    if serial and serial.startswith("/dev/"):
        return serial
    usb = USB[board]
    if board in ONBOARD_HUB and not serial:
        return _onboard_hub_port(board, usb, ports)
    cands = devices(usb, ports)
    if serial:
        cands = [p for p in cands if (p.serial_number or "").lower() == serial.lower()]
    if len(cands) == 1:
        return cands[0].device
    kind = " / ".join(KINDS[u] for u in _usbs(usb))
    if not cands:
        raise NotFound(f"No {board} board on USB (no {kind}{' ' + serial if serial else ''}).")
    listed = ", ".join(f"{p.device} ({p.serial_number})" for p in cands)
    raise NotFound(f"More than one {kind} on USB: {listed}. Pass the {board}'s serial number.")


def paced(port, ports=None):
    """Whether writes to PORT have to be paced: it's on a bridge in PACED."""
    return any(p.device == port and (p.vid, p.pid) in PACED
               for p in (comports() if ports is None else ports))


def command_ports(ports=None):
    """Ports of boards that take serial commands, USB Serial/JTAG first."""
    # One entry per USB device kind, so a kind that several boards share (or
    # that a board lists beside another) yields each port once. A board in
    # ONBOARD_HUB shows all its kinds at once, so only its first is listed.
    kinds = dict.fromkeys(u for b in COMMANDS
                          for u in _usbs(USB[b])[:1 if b in ONBOARD_HUB else None])
    return [p.device for usb in kinds for p in devices(usb, ports)]


def main(argv):
    if argv[1:2] == ["--list"]:
        for usb, kind in KINDS.items():
            boards = "/".join(b for b, u in USB.items() if usb in _usbs(u))
            for p in devices(usb):
                print(f"{p.device}  {kind} {p.serial_number}  ({boards})")
        return 0
    if len(argv) not in (2, 3) or argv[1] not in USB:
        print(__doc__.split("\n\n")[1] + "\nboards: " + " ".join(USB), file=sys.stderr)
        return 2
    try:
        print(find(argv[1], argv[2] if len(argv) == 3 else None))
    except NotFound as e:
        print(e, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
