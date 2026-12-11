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

"""WG1200 boot smoke test in Espressif's ESP32-S3 QEMU.

Composes the 16 MB flash of a WG1200 as tools/wg1200_dualboot.sh leaves it
(the dual-boot partition table at 0xC000, otadata choosing ota_1 at 0x13000,
Muse in ota_1 at 0x820000; otadata's and ota_1's offsets come from the
partition table itself) with the build's bootloader at 0x0, boots it in
`qemu-system-xtensa -M esp32s3 -m 8M`, keeps UART0's output and checks how far
the boot got:

    rom         the ROM loaded the second-stage bootloader
    bootloader  the bootloader read the dual-boot partition table
    app-loaded  it loaded the app from ota_1
    app-start   the app's own startup printed its description
    app-main    app_main ran
    muse-init   Muse picked the WG1200 board

The bootloader at 0x0 is the build's own: a unit keeps WeatherXM's Secure Boot
V2 bootloader there (wg1200_dualboot.sh never writes 0x0), so the `rom` and
`bootloader` stages check this build's bootloader, not the unit's.

Each stage needs the ones before it, in that order, with no panic on the way.
The emulated machine has no WG1200 peripherals: after muse-init the board
driver finds no PCA9535 I/O expander and stops the boot. That stop, and only
that one, is not a failure; a CPU exception anywhere is.

What QEMU can't run: the hardware build reads flash in QIO mode and runs its
code from PSRAM. In the emulator such an app cannot read its own image back
from flash, so its startup stops at ESP-IDF's check of the app's own signature
(which of the two settings the emulator gets wrong has not been separated).
Boot the hardware build with `--until app-start` (the whole boot chain) and the
QEMU build (devices/sdkconfig.muse-wxm-wg1200-qemu: the same source, DIO flash,
no execution from PSRAM) with `--until muse-init`.

    tools/qemu_wg1200_boot.py --build-dir build-muse-wxm-wg1200 --until app-start
    tools/qemu_wg1200_boot.py --build-dir build-muse-wxm-wg1200-qemu
    tools/qemu_wg1200_boot.py --check-log wg1200_qemu_boot.log   # no QEMU needed

Nothing here touches hardware: no serial port, no esptool, no eFuse. The QEMU
process this script starts is always stopped when the script ends; no other
process is signalled.
"""
from __future__ import annotations

import argparse
import binascii
import glob
import hashlib
import os
import re
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass, field
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import wg1200_unit  # noqa: E402  (the image checks install and boot-muse use)

QEMU_PROG = "qemu-system-xtensa"
QEMU_MACHINE = "esp32s3"
QEMU_PSRAM = "8M"            # the WG1200's ESP32-S3R8: 8 MB octal PSRAM
FLASH_SIZE = 16 * 1024 * 1024
# A 1024-byte eFuse image of an ESP32-S3 revision v0.3, as ESP-IDF's
# tools/idf_py_actions/qemu_ext.py makes it: zero but for byte 38.
EFUSE_SIZE = 1024
EFUSE_CHIP_REV_BYTE = (38, 0x0C)

BOOTLOADER_OFFSET = 0x0
PARTITION_TABLE_OFFSET = 0xC000          # CONFIG_PARTITION_TABLE_OFFSET, devices/sdkconfig.muse-wxm-wg1200
PARTITION_TABLE_SIZE = 0x1000
APP_PARTITION = "ota_1"                  # where tools/wg1200_dualboot.sh installs Muse
# (type, subtype, offset, size) of the entries this places or needs, as in
# partitions_wg1200_dualboot.csv (the installer compares the whole table).
OTADATA_ENTRY = (0x01, 0x00, 0x13000, 0x2000)       # data, ota
APP_ENTRY = (0x00, 0x11, 0x820000, 0x400000)        # app, ota_1
MUSE_NVS_ENTRY = (0x01, 0x02, 0xF21000, 0x10000)    # data, nvs
SECTOR = 0x1000

EXIT_FAIL = 1
EXIT_ENV = 2


class BootError(Exception):
    """A failure with a message meant for the user (no traceback)."""

    def __init__(self, message: str, code: int = EXIT_FAIL):
        super().__init__(message)
        self.code = code


def log(msg: str) -> None:
    print(f"[qemu-wg1200] {msg}", flush=True)


# ---------------------------------------------------------------------------
# Partition table, otadata, app image
# ---------------------------------------------------------------------------
@dataclass(frozen=True)
class Partition:
    label: str
    type: int
    subtype: int
    offset: int
    size: int


def parse_partition_table(table: bytes) -> list[Partition]:
    """The entries of a binary ESP-IDF partition table, its MD5 checked."""
    parts: list[Partition] = []
    md5 = hashlib.md5()
    for at in range(0, len(table), 32):
        entry = table[at:at + 32]
        if len(entry) < 32:
            break
        if entry[:2] == b"\xaa\x50":
            ptype, subtype, offset, size = struct.unpack_from("<BBII", entry, 2)
            label = entry[12:28].split(b"\0", 1)[0].decode("ascii", "replace")
            parts.append(Partition(label, ptype, subtype, offset, size))
            md5.update(entry)
        elif entry[:2] == b"\xeb\xeb":
            if entry[16:] != md5.digest():
                raise BootError("partition table: its MD5 does not match its entries")
        else:
            break   # the 0xFF end, or not a partition table
    if not parts:
        raise BootError("partition table: no entries (not an ESP-IDF partition table)")
    return parts


def find_partition(parts: list[Partition], label: str) -> Partition:
    for part in parts:
        if part.label == label:
            return part
    raise BootError(f"partition table has no `{label}` partition (found: {', '.join(p.label for p in parts)})")


def make_otadata(slot: int) -> bytes:
    """The two otadata sectors that select an OTA slot, as tools/wg1200_dualboot.sh
    (tools/wg1200_unit.py) writes them: slot 1 is ota_1 (Muse), 0 is ota_0, -1 is
    blank (factory)."""

    def entry(seq: int) -> bytes:
        crc = binascii.crc32(struct.pack("<I", seq), 0xFFFFFFFF) & 0xFFFFFFFF
        head = struct.pack("<I20sII", seq, b"\xff" * 20, 0x00000002, crc)   # ESP_OTA_IMG_VALID
        return head + b"\xff" * (SECTOR - len(head))

    if slot < 0:
        return b"\xff" * (2 * SECTOR)
    if slot == 0:
        return entry(3) + entry(2)
    if slot == 1:
        return entry(1) + entry(2)
    raise BootError(f"otadata: no WG1200 OTA slot {slot}")


OTA_IMG_INVALID, OTA_IMG_ABORTED = 3, 4    # esp_ota_img_states_t: the bootloader skips these


def otadata_slot(otadata: bytes, slots: int = 2) -> int:
    """The OTA slot the bootloader takes from otadata (-1: none valid, factory)."""
    if len(otadata) < 2 * SECTOR:
        raise BootError(f"otadata: {len(otadata)} bytes, shorter than its two {SECTOR}-byte sectors")
    best: int | None = None
    for at in (0, SECTOR):
        seq, _, state, crc = struct.unpack_from("<I20sII", otadata, at)
        if (seq != 0xFFFFFFFF and state not in (OTA_IMG_INVALID, OTA_IMG_ABORTED) and
                crc == binascii.crc32(struct.pack("<I", seq), 0xFFFFFFFF) & 0xFFFFFFFF):
            best = seq if best is None else max(best, seq)
    if best is None:
        return -1
    return ((best - 1) & 0xFFFFFFFF) % slots    # the bootloader's uint32_t arithmetic: sequence 0 is ota_1


@dataclass(frozen=True)
class AppImage:
    project: str
    version: str
    idf: str
    image_len: int      # header, segments, checksum and SHA-256: without a signature
    signed: bool        # a whole Secure Boot V2 signature block follows the image


def inspect_app(image: bytes) -> AppImage:
    """What an ESP32-S3 app image says about itself, and whether it is signed. The
    image must be whole, by the check tools/wg1200_unit.py uses for install and
    boot-muse: segments, checksum, the SHA-256 if appended and, if it has one, its
    whole signature block."""
    if len(image) < 24 + 8 + 256 or image[0] != 0xE9:
        raise BootError("app image: no ESP image header (0xE9)")
    segments, hash_appended = image[1], image[23]
    if struct.unpack_from("<H", image, 12)[0] != 0x0009:
        raise BootError("app image: not built for the ESP32-S3 (chip id 9)")
    at = 24
    for _ in range(segments):
        if at + 8 > len(image):
            raise BootError("app image: truncated in its segment headers")
        at += 8 + struct.unpack_from("<I", image, at + 4)[0]
    at = (at + 16) & ~15            # the checksum byte, padded to 16
    if hash_appended:
        at += 32
    if at > len(image):
        raise BootError("app image: shorter than its segments say")
    desc = 24 + 8                   # esp_app_desc_t opens the first segment
    if struct.unpack_from("<I", image, desc)[0] != 0xABCD5432:
        raise BootError("app image: no application description (not an ESP-IDF app)")

    def text(offset: int, size: int) -> str:
        return image[desc + offset:desc + offset + size].split(b"\0", 1)[0].decode("utf-8", "replace")

    problem = wg1200_unit.completeness_problem(image, signature_required=False)
    if problem:
        raise BootError(f"app image: {problem}")
    signed = wg1200_unit.signature_problem(image) is None
    return AppImage(text(48, 32), text(16, 32), text(112, 32), at, signed)


def check_dualboot_layout(parts: list[Partition]) -> None:
    """Refuses a table that isn't partitions_wg1200_dualboot.csv where this tool
    and the bootloader rely on it: otadata, ota_1 and muse_nvs in place, and
    exactly two OTA app slots (the bootloader reads otadata against that count).
    The same rules hold for a table composed here and one a boot log prints."""
    find_partition(parts, "otadata")
    find_partition(parts, APP_PARTITION)
    if not any(part.label == "muse_nvs" for part in parts):     # the stock table has otadata and ota_1 too
        raise BootError("partition table has no `muse_nvs` partition: not the dual-boot table "
                        "(partitions_wg1200_dualboot.csv); WeatherXM's stock table has none")
    ota_apps = sorted(part.subtype for part in parts if part.type == 0x00 and 0x10 <= part.subtype <= 0x1F)
    if ota_apps != [0x10, 0x11]:
        raise BootError("partition table: OTA app partitions are "
                        f"{', '.join(f'{st:#04x}' for st in ota_apps) or 'none'}, not ota_0 and ota_1 (0x10, 0x11)")
    for label, entry in (("otadata", OTADATA_ENTRY), (APP_PARTITION, APP_ENTRY), ("muse_nvs", MUSE_NVS_ENTRY)):
        part = find_partition(parts, label)
        if (part.type, part.subtype, part.offset, part.size) != entry:
            raise BootError(f"partition table: {part.label} is {part.size:#x} bytes at {part.offset:#x} "
                            f"(type {part.type:#04x}/{part.subtype:#04x}), not the dual-boot table's "
                            f"{entry[3]:#x} bytes at {entry[2]:#x} (type {entry[0]:#04x}/{entry[1]:#04x})")


def compose_flash(bootloader: bytes, table: bytes, app: bytes, otadata: bytes | None = None,
                  flash_size: int = FLASH_SIZE) -> tuple[bytes, dict[str, tuple[int, int]]]:
    """The flash of a WG1200 with Muse installed: 0xFF but for the four files.

    Returns the image and where each file went (offset, length)."""
    parts = parse_partition_table(table)
    check_dualboot_layout(parts)
    ota = find_partition(parts, "otadata")
    slot = find_partition(parts, APP_PARTITION)
    if otadata is None:
        otadata = make_otadata(1)
    if otadata_slot(otadata) != 1:
        raise BootError(f"otadata does not select {APP_PARTITION}: the bootloader would not start Muse")
    placed = [
        ("bootloader", BOOTLOADER_OFFSET, bootloader, PARTITION_TABLE_OFFSET - BOOTLOADER_OFFSET),
        ("partition table", PARTITION_TABLE_OFFSET, table, PARTITION_TABLE_SIZE),
        ("otadata", ota.offset, otadata, ota.size),
        (f"app ({APP_PARTITION})", slot.offset, app, slot.size),
    ]
    flash = bytearray(b"\xff" * flash_size)
    where: dict[str, tuple[int, int]] = {}
    for name, offset, data, room in placed:
        if not data:
            raise BootError(f"{name}: empty file")
        if len(data) > room:
            raise BootError(f"{name}: {len(data)} bytes, more than the {room} bytes at {offset:#x} hold")
        if offset + len(data) > flash_size:
            raise BootError(f"{name}: does not fit the {flash_size >> 20} MB flash")
        flash[offset:offset + len(data)] = data
        where[name] = (offset, len(data))
    return bytes(flash), where


def make_efuse() -> bytes:
    efuse = bytearray(EFUSE_SIZE)
    efuse[EFUSE_CHIP_REV_BYTE[0]] = EFUSE_CHIP_REV_BYTE[1]
    return bytes(efuse)


# ---------------------------------------------------------------------------
# Boot log
# ---------------------------------------------------------------------------
# Each stage and the line that shows it, in boot order.
STAGES: list[tuple[str, str, re.Pattern[str]]] = [
    ("rom", "ROM loaded the second-stage bootloader", re.compile(r"boot: ESP-IDF \S+ 2nd stage bootloader")),
    # The end of the table it printed, once that table passes check_dualboot_layout.
    ("bootloader", "bootloader read the dual-boot partition table", re.compile(r"boot: End of partition table")),
    ("app-loaded", "bootloader loaded the app from ota_1",
     re.compile(r"boot: Loaded app from partition at offset 0x820000")),
    ("app-start", "the app's startup printed its description", re.compile(r"app_init: Project name:\s+muse-gadget")),
    ("app-main", "app_main ran", re.compile(r"main_task: Calling app_main\(\)")),
    ("muse-init", "Muse picked the WG1200 board", re.compile(r"board: WeatherXM WG1200")),
]
STAGE_NAMES = [name for name, _, _ in STAGES]
# A row of the partition table the bootloader prints, in ESP-IDF v6.0.3's own
# columns ("%2d %-16s %-16s %02x %02x %08x %08x", bootloader_utility.c): the label
# is its whole 16-character field, spaces included, then usage, type, subtype,
# offset and length in hex.
TABLE_ROW_RE = re.compile(r"boot: ([ \d]\d) (.{16}) (.{16}) ([0-9a-fA-F]{2}) ([0-9a-fA-F]{2}) "
                          r"([0-9a-fA-F]{8}) ([0-9a-fA-F]{8})\s*$")

# A CPU exception or memory fault: never expected, at any stage.
FAULT_RE = re.compile(r"Guru Meditation Error|Stack smashing protect failure|Stack canary watchpoint|"
                      r"CORRUPT HEAP|Backtrace:.*\|<-CORRUPTED")
# The firmware stopping itself.
ABORT_RE = re.compile(r"abort\(\) was called|assert failed|ESP_ERROR_CHECK failed")
# The one stop the emulated machine always reaches: the board driver's init
# finds no PCA9535 on I2C0 (boards/board_wxm_wg1200.c, ESP_RETURN_ON_ERROR's line)
# and muse_app.c's ESP_ERROR_CHECK(board->init()) stops the boot.
# (Its timestamp is ticks or, with CONFIG_LOG_TIMESTAMP_SOURCE_SYSTEM, a clock.)
NO_HARDWARE_RE = re.compile(r"E \([^)]*\) board_wg1200: init\(\d+\): PCA9535 probe\s*$")
# The probe found nothing: ESP_ERR_NOT_FOUND (a NACK) or ESP_ERR_TIMEOUT (what QEMU's I2C gives).
NO_HARDWARE_STOP_RE = re.compile(r"ESP_ERROR_CHECK failed: esp_err_t 0x10[57]\b")
# Builds that print ESP_ERROR_CHECK's details name the expression after it
# ("expression: ..."); then it calls abort(), and the chip restarts.
CHECK_EXPRESSION_RE = re.compile(r"(?:^|\s)expression: (\S.*?)\s*$")
ABORT_CALLED_RE = re.compile(r"abort\(\) was called")
REBOOT_RE = re.compile(r"(?:^|\s)Rebooting\.\.\.")
TABLE_START_RE = re.compile(r"boot: Partition Table:")
SECOND_BOOT_RE = re.compile(r"(?:^|\s)ESP-ROM:")
# What a capture adds to each line: log colours (CONFIG_LOG_COLORS) and the
# timestamp `idf.py monitor --timestamps` puts in front.
ANSI_RE = re.compile(r"\x1b\[[0-9;]*m")
MONITOR_STAMP_RE = re.compile(r"^\[?\d{4}-\d{2}-\d{2}[ T]\d{2}:\d{2}:\d{2}(?:[.,]\d+)?\]?\s+")


def plain(line: str) -> str:
    """A captured line as the firmware printed it."""
    return MONITOR_STAMP_RE.sub("", ANSI_RE.sub("", line), count=1)


@dataclass
class BootResult:
    reached: list[str] = field(default_factory=list)
    ok: bool = False
    failure: str = ""
    note: str = ""
    ended: bool = False     # the log shows the first boot's end (its restart)

    @property
    def last(self) -> str:
        return self.reached[-1] if self.reached else "nothing"


def check_boot_log(text: str, until: str = "muse-init") -> BootResult:
    """How far the first boot in a UART log got, and whether that is `until`.

    Only the first boot counts: after a stop the chip restarts and prints the
    same lines again."""
    if until not in STAGE_NAMES:
        raise BootError(f"unknown stage `{until}` (stages: {', '.join(STAGE_NAMES)})", EXIT_ENV)
    wanted = STAGES[:STAGE_NAMES.index(until) + 1]
    result = BootResult()
    lines = [plain(line) for line in text.replace("\r", "").split("\n")]
    booted = False
    hardware_missing = False
    table: list[Partition] = []     # this boot's printed partition table
    stopping = ""                   # board->init()'s ESP_ERROR_CHECK line, until its abort
    stopped = False
    past = False                    # a stop after the stage asked for: only faults still count
    for line in lines:
        if SECOND_BOOT_RE.search(line):
            if booted or result.reached:
                result.ended = True
                break               # the restart after a stop: the first boot is over
            booted = True
        done = len(result.reached) == len(wanted)
        if FAULT_RE.search(line):
            result.failure = f"CPU exception after `{result.last}`: {line.strip()}"
            return result
        if past:
            continue
        if stopping:
            if stopped:
                if REBOOT_RE.search(line):
                    result.ended = True
                continue            # the rest of the first boot: only a fault (above) still counts
            expression = CHECK_EXPRESSION_RE.search(line)
            if expression and expression.group(1) != "board->init()":
                result.failure = (f"the firmware stopped after `{result.last}`, not at the PCA9535 probe: "
                                  f"ESP_ERROR_CHECK({expression.group(1)})")
                return result
            if ABORT_CALLED_RE.search(line):
                stopped = True      # the abort() that ESP_ERROR_CHECK calls
                continue
            if ABORT_RE.search(line):
                result.failure = f"the firmware stopped again after `{stopping}`: {line.strip()}"
                return result
            continue
        if done and NO_HARDWARE_RE.search(line):
            hardware_missing = True
        if TABLE_START_RE.search(line):
            table = []              # only this boot's table counts
        row = TABLE_ROW_RE.search(line)
        if row:
            table.append(Partition(row.group(2).rstrip(" "), int(row.group(4), 16), int(row.group(5), 16),
                                   int(row.group(6), 16), int(row.group(7), 16)))
        if ABORT_RE.search(line):
            if not done:
                result.failure = f"the firmware stopped after `{result.last}`: {line.strip()}"
                return result
            if until == STAGE_NAMES[-1]:
                if hardware_missing and NO_HARDWARE_STOP_RE.search(line):
                    stopping = line.strip()
                    continue
                result.failure = f"the firmware stopped after `{result.last}`, not at the PCA9535 probe: {line.strip()}"
                return result
            result.note = f"a later stop is outside this check: {line.strip()}"
            past = True             # the rest of this boot is read for faults only
            continue
        if not done and wanted[len(result.reached)][2].search(line):
            if wanted[len(result.reached)][0] == "bootloader":
                try:
                    check_dualboot_layout(table)
                except BootError as exc:
                    result.failure = f"the bootloader read another partition table after `{result.last}`: {exc}"
                    return result
            result.reached.append(wanted[len(result.reached)][0])
    if len(result.reached) < len(wanted):
        missing = wanted[len(result.reached)]
        result.failure = f"never reached `{missing[0]}` ({missing[1]}); got as far as `{result.last}`"
        return result
    if until == STAGE_NAMES[-1]:
        if not stopped:
            # Without the PCA9535 the boot cannot go on: no stop means a hang or a cut log.
            result.failure = f"never reached the stop at board init (no PCA9535) after `{result.last}`"
            return result
        result.note = "then stopped at board init: the emulated machine has no PCA9535 (expected)"
    result.ok = True
    return result


def log_decides(text: str, until: str) -> bool:
    """Whether a growing log already says how the boot ended."""
    result = check_boot_log(complete_lines(text), until)
    if result.failure and (result.ended or not result.failure.startswith("never reached")):
        return True                 # a panic, or the boot ended short: nothing more to wait for
    if not result.ok:
        return False
    # muse-init: wait for the board-init stop and the rest of that boot (a fault in
    # its backtrace still fails), up to the restart.
    return until != STAGE_NAMES[-1] or result.ended


def complete_lines(text: str) -> str:
    """The log without a last line still being printed."""
    return text[:text.rfind("\n") + 1]


# ---------------------------------------------------------------------------
# QEMU
# ---------------------------------------------------------------------------
def find_qemu(explicit: str | None) -> str:
    candidates: list[str] = []
    if explicit:
        candidates.append(explicit)
    elif os.environ.get("WXM_QEMU"):
        candidates.append(os.environ["WXM_QEMU"])
    else:
        on_path = shutil.which(QEMU_PROG)
        if on_path:
            candidates.append(on_path)
        tools = os.environ.get("IDF_TOOLS_PATH", str(Path.home() / ".espressif"))
        candidates += sorted(glob.glob(os.path.join(tools, "tools", "qemu-xtensa", "*", "qemu", "bin", QEMU_PROG)),
                             reverse=True)
    hint = ("Install Espressif's QEMU (upstream QEMU has no ESP32-S3 machine):\n"
            "    python $IDF_PATH/tools/idf_tools.py install qemu-xtensa\n"
            "or pass --qemu /path/to/qemu-system-xtensa (or set WXM_QEMU).")
    rejected: list[str] = []
    for cand in candidates:
        if not (os.path.isfile(cand) and os.access(cand, os.X_OK)):
            rejected.append(f"{cand}: not an executable file")
            continue
        try:
            machines = subprocess.run([cand, "-M", "help"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                      text=True, timeout=20).stdout
        except (OSError, subprocess.SubprocessError) as exc:
            rejected.append(f"{cand}: cannot run ({exc})")
            continue
        if re.search(rf"^{QEMU_MACHINE}\s", machines, re.MULTILINE):
            return cand
        rejected.append(f"{cand}: no `{QEMU_MACHINE}` machine (not Espressif's fork)")
    detail = ("\n  " + "\n  ".join(rejected)) if rejected else ""
    raise BootError(f"no usable `{QEMU_PROG}` found.{detail}\n{hint}", EXIT_ENV)


def _qopt(path: Path) -> str:
    """A path as a QEMU option value (a literal comma is written `,,`)."""
    return str(path).replace(",", ",,")


def qemu_command(qemu: str, flash: Path, efuse: Path, uart_log: Path, octal_psram: bool = True) -> list[str]:
    cmd = [
        qemu,
        "-M", QEMU_MACHINE,
        "-m", QEMU_PSRAM,
        "-drive", f"file={_qopt(flash)},if=mtd,format=raw",
        "-drive", f"file={_qopt(efuse)},if=none,format=raw,id=efuse",
        "-global", f"driver=nvram.{QEMU_MACHINE}.efuse,property=drive,value=efuse",
        "-global", f"driver=timer.{QEMU_MACHINE}.timg,property=wdt_disable,value=true",
    ]
    if octal_psram:
        cmd += ["-global", "driver=ssi_psram,property=is_octal,value=true"]
    cmd += [
        "-display", "none",
        "-monitor", "none",
        # UART0: the firmware's log, kept in the file as it is printed.
        "-chardev", f"file,id=uart0,path={_qopt(uart_log)}",
        "-serial", "chardev:uart0",
    ]
    return cmd


def run_qemu(cmd: list[str], uart_log: Path, until: str, timeout: float) -> tuple[str, str]:
    """Boots until the log says how the boot ended, or the timeout. Returns the
    UART log and QEMU's own output. The QEMU started here is always stopped."""
    with tempfile.TemporaryFile() as qemu_out:
        proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=qemu_out, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                if proc.poll() is not None:
                    break
                time.sleep(0.25)
                if uart_log.is_file() and log_decides(uart_log.read_text(errors="replace"), until):
                    time.sleep(0.5)     # let the lines after the deciding one arrive
                    break
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)
        qemu_out.seek(0)
        own = qemu_out.read().decode("utf-8", "replace")
    text = uart_log.read_text(errors="replace") if uart_log.is_file() else ""
    return text, own


# ---------------------------------------------------------------------------
def first_boot(text: str) -> str:
    """The log up to the chip's first restart: a ROM banner once a boot has begun
    (its own ROM banner or its bootloader's first line), as check_boot_log ends it."""
    out: list[str] = []
    booted = False
    for line in text.replace("\r", "").split("\n"):
        if SECOND_BOOT_RE.search(plain(line)):
            if booted:
                break
            booted = True
        elif STAGES[0][2].search(plain(line)):
            booted = True
        out.append(line)
    return "\n".join(out).rstrip("\n") + "\n"


def report(result: BootResult, until: str) -> int:
    for name, what, _ in STAGES[:STAGE_NAMES.index(until) + 1]:
        log(f"  {'ok  ' if name in result.reached else 'MISS'} {name:11s} {what}")
    if result.ok:
        log(f"PASS: boot reached `{until}`" + (f"; {result.note}" if result.note else ""))
        return 0
    log(f"FAIL: {result.failure}")
    return EXIT_FAIL


def check_output(out: Path) -> None:
    """Outputs replace only a regular file: never a device such as /dev/null, nor
    a symbolic link (the file it points to would keep its old contents)."""
    try:
        if out.is_symlink():
            raise BootError(f"{out}: a symbolic link; give the file itself", EXIT_ENV)
        if out.exists() and not out.is_file():
            raise BootError(f"{out}: not a regular file", EXIT_ENV)
        out.parent.mkdir(parents=True, exist_ok=True)       # a file in the way fails here, not after a boot
    except OSError as exc:
        raise BootError(f"{out}: {exc.strerror}", EXIT_ENV) from exc


def write_private(out: Path, data: bytes) -> None:
    """Writes data over out through a new 0600 file beside it, whatever out's old
    mode (as tools/muse/mcuboot_wrap.py does): the app can hold the SDK token."""
    check_output(out)
    try:
        fd, tmp = tempfile.mkstemp(prefix=out.name + ".", dir=out.parent)
    except OSError as exc:
        raise BootError(f"{out}: cannot write beside it: {exc.strerror}", EXIT_ENV) from exc
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
        os.replace(tmp, out)
    except BaseException as exc:
        Path(tmp).unlink(missing_ok=True)
        if isinstance(exc, OSError):
            raise BootError(f"{out}: {exc.strerror}", EXIT_ENV) from exc
        raise


def main(argv: list[str] | None = None) -> int:
    # Everything this writes is private, as tools/muse/board.sh keeps build
    # outputs: the files QEMU gets and the directories made here by the umask,
    # the outputs by write_private.
    old_umask = os.umask(0o077)
    try:
        return _main(argv)
    finally:
        os.umask(old_umask)


def _main(argv: list[str] | None) -> int:
    ap = argparse.ArgumentParser(description="Boot a WG1200 Muse build in Espressif's ESP32-S3 QEMU and check "
                                             "how far the boot gets.")
    ap.add_argument("--build-dir", type=Path, help="an ESP-IDF build directory (bootloader/bootloader.bin, "
                    "partition_table/partition-table.bin, muse-gadget.bin)")
    ap.add_argument("--bootloader", type=Path, help="bootloader.bin (instead of the build directory's)")
    ap.add_argument("--partition-table", type=Path, help="partition-table.bin (instead of the build directory's)")
    ap.add_argument("--app", type=Path, help="the app image (instead of the build directory's muse-gadget.bin)")
    ap.add_argument("--otadata", type=Path, help="otadata selecting ota_1 (default: made here)")
    ap.add_argument("--until", default="muse-init", choices=STAGE_NAMES,
                    help="the stage the boot must reach (default: muse-init)")
    ap.add_argument("--log", type=Path, default=Path("wg1200_qemu_boot.log"),
                    help="where the first boot's UART0 log goes (default: wg1200_qemu_boot.log)")
    ap.add_argument("--flash-out", type=Path, help="keep the composed 16 MB flash image here")
    ap.add_argument("--compose-only", action="store_true", help="compose the flash image (--flash-out) and stop")
    ap.add_argument("--check-log", type=Path, metavar="LOG", help="only check an existing UART log; no QEMU")
    ap.add_argument("--inspect", type=Path, metavar="APP", help="only print what an app image says about itself "
                    "(project, version, ESP-IDF, signed or unsigned, length); no QEMU")
    ap.add_argument("--write-otadata", type=Path, metavar="FILE", help="only write the otadata that selects ota_1 "
                    "(as tools/wg1200_dualboot.sh install does); no QEMU")
    ap.add_argument("--timeout", type=float, default=90.0, metavar="SEC", help="how long the boot may take (default 90)")
    ap.add_argument("--qemu", metavar="PATH", help="qemu-system-xtensa (default: WXM_QEMU, PATH, IDF_TOOLS_PATH)")
    ap.add_argument("--no-octal-psram", action="store_true", help="emulate quad PSRAM instead of the WG1200's octal")
    args = ap.parse_args(argv)

    try:
        if args.check_log:
            return report(check_boot_log(args.check_log.read_text(errors="replace"), args.until), args.until)

        if args.inspect:
            info = inspect_app(args.inspect.read_bytes())
            print(f"project={info.project} version={info.version} idf={info.idf} "
                  f"signed={'yes' if info.signed else 'no'} image_len={info.image_len}")
            return 0
        if args.write_otadata:
            write_private(args.write_otadata, make_otadata(1))
            return 0

        build = args.build_dir
        bootloader = args.bootloader or (build / "bootloader" / "bootloader.bin" if build else None)
        table = args.partition_table or (build / "partition_table" / "partition-table.bin" if build else None)
        app = args.app or (build / "muse-gadget.bin" if build else None)
        for name, path in (("--bootloader", bootloader), ("--partition-table", table), ("--app", app)):
            if path is None:
                raise BootError(f"give --build-dir or {name}", EXIT_ENV)
            if not path.is_file():
                raise BootError(f"{path} not found: build the WG1200 first", EXIT_ENV)
        app_bytes = app.read_bytes()
        info = inspect_app(app_bytes)
        otadata = args.otadata.read_bytes() if args.otadata else None
        flash, where = compose_flash(bootloader.read_bytes(), table.read_bytes(), app_bytes, otadata)
        log(f"app {app.name}: {info.project} {info.version} (ESP-IDF {info.idf}), "
            f"{'signed' if info.signed else 'unsigned'}, {len(app_bytes)} bytes")
        for name, (offset, size) in where.items():
            log(f"  {offset:#08x}  {size:>8} bytes  {name}")
        if not info.signed and STAGE_NAMES.index(args.until) > STAGE_NAMES.index("app-loaded"):
            log("note: an unsigned image stops in the app's startup (ESP-IDF checks its own signature); "
                "boot the build's signed muse-gadget.bin, or use --until app-loaded")

        if args.compose_only:
            if not args.flash_out:
                raise BootError("--compose-only needs --flash-out", EXIT_ENV)
            write_private(args.flash_out, flash)
            log(f"flash image written to {args.flash_out}")
            return 0

        for out in (args.log, args.flash_out):     # before the boot, not after it
            if out:
                check_output(out)
        qemu = find_qemu(args.qemu)

        def on_signal(signum, _frame):
            raise KeyboardInterrupt(f"signal {signum}")

        for sig in (signal.SIGTERM, signal.SIGHUP):
            signal.signal(sig, on_signal)

        with tempfile.TemporaryDirectory(prefix="wg1200-qemu-") as tmp:
            flash_path = Path(tmp) / "flash.bin"     # QEMU writes to it: --flash-out keeps the composed image
            efuse_path = Path(tmp) / "efuse.bin"
            uart_path = Path(tmp) / "uart.log"
            flash_path.write_bytes(flash)
            if args.flash_out:
                write_private(args.flash_out, flash)
            efuse_path.write_bytes(make_efuse())
            cmd = qemu_command(qemu, flash_path, efuse_path, uart_path, not args.no_octal_psram)
            log(f"booting in {qemu} (up to {args.timeout:.0f} s, until `{args.until}`)")
            text, own = run_qemu(cmd, uart_path, args.until, args.timeout)
        saved = first_boot(text).replace("\0", "")     # the Wi-Fi library prints one: keep the log plain text
        write_private(args.log, saved.encode())
        log(f"UART0 log of the first boot: {args.log} ({len(saved.splitlines())} lines)")
        if not text.strip():
            raise BootError(f"QEMU printed nothing on UART0. Its own output:\n{own[-2000:]}")
        return report(check_boot_log(text, args.until), args.until)     # the whole capture, as saved
    except BootError as exc:
        print(f"[qemu-wg1200] ERROR: {exc}", file=sys.stderr, flush=True)
        return exc.code
    except KeyboardInterrupt as exc:
        print(f"\n[qemu-wg1200] interrupted ({exc or 'Ctrl-C'})", file=sys.stderr, flush=True)
        return 130


if __name__ == "__main__":
    sys.exit(main())
