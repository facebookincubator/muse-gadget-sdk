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

"""What tools/wg1200_dualboot.sh does on the WG1200 itself, each command over
one esptool connection (with esptool's flasher stub, as its command line runs)
from its first read to its last write: the unit that was checked is the unit
that is written, even if the port's device name later moves to another board.

    wg1200_unit.py backup PORT BAUD BACKUP_DIR
    wg1200_unit.py install PORT BAUD TABLE IMAGE BACKUP_DIR   (writes the selector last)
    wg1200_unit.py boot-weatherxm PORT BAUD
    wg1200_unit.py boot-muse PORT BAUD
    wg1200_unit.py check-table FILE [installed]     (a file; no unit)

Every command on a unit first reads its partition table and stops, writing
nothing, unless it is the stock WG1200 table or that table with muse_nvs
(partitions_wg1200_dualboot.csv; boot-muse: only the dual-boot one).
"""

from __future__ import annotations

import binascii
import datetime
import functools
import hashlib
import operator
import os
import struct
import sys
from pathlib import Path

LAYOUT_CSV = Path(__file__).resolve().parents[1] / "partitions_wg1200_dualboot.csv"

TABLE_AT, TABLE_SIZE = 0x00C000, 0x1000
OTADATA_AT, OTADATA_SIZE = 0x013000, 0x2000
OTA_0_AT, OTA_1_AT, APP_SIZE = 0x420000, 0x820000, 0x400000
HEADER_SIZE = 0x120   # image header, first segment header and esp_app_desc_t
MUSE_PROJECT = "muse-gadget"
ESP32_S3_CHIP_ID = 9   # esp_image_header_t chip_id
# Secure Boot V2's signature sector follows the image at its next 4 KB boundary: up to
# three blocks (ets_secure_boot_signature_t: magic, version, the image's digest, RSA key,
# signature, a CRC of the 1196 bytes before it, then 16 zero bytes), one per signing
# key, erased after.
SIGNATURE_ALIGN, SIGNATURE_BLOCK, SIGNATURE_CRC_AT, SIGNATURE_BLOCKS = 0x1000, 1216, 1196, 3
NO_SIGNATURE = "it has no signature block"

# What backup saves, each region read whole: (offset, size, file).
BACKUP_REGIONS = [
    (0x000000, 0x16000, "low_flash_0x0_to_0x16000.bin"),
    (TABLE_AT, TABLE_SIZE, "partition-table.bin"),
    (0x00D000, 0x2000, "esp_secure_cert.bin"),
    (0x00F000, 0x4000, "nvs.bin"),
    (OTADATA_AT, OTADATA_SIZE, "otadata.bin"),
    (0x015000, 0x1000, "phy_init.bin"),
    (0xC20000, 0x1000, "nvs_key.bin"),
    (OTA_1_AT, APP_SIZE, "ota_1.bin"),   # the slot install writes: stock firmware may run from it
]
# What install needs from a backup of this chip: everything it writes, and the chip's MAC.
BACKUP_NEEDS = {"mac.txt": 18, "partition-table.bin": TABLE_SIZE, "otadata.bin": OTADATA_SIZE,
                "ota_1.bin": APP_SIZE}


class Stop(Exception):
    """The command stops here; its message says why. written: the unit (or a backup
    directory) may already hold part of what the command writes."""

    def __init__(self, message: str, written: bool = False):
        super().__init__(message)
        self.written = written


CHECKOUT = Path(__file__).resolve().parents[2]


# ---- The partition table ------------------------------------------------------------------

TYPES = {"app": 0x00, "data": 0x01}
SUBTYPES = {
    0x00: {"factory": 0x00, "test": 0x20, **{f"ota_{n}": 0x10 + n for n in range(16)}},
    0x01: {"ota": 0x00, "phy": 0x01, "nvs": 0x02, "coredump": 0x03, "nvs_keys": 0x04,
           "efuse": 0x05, "undefined": 0x06, "fat": 0x81, "spiffs": 0x82, "littlefs": 0x83},
}
FLAGS = {"encrypted": 1, "readonly": 2}


def _number(text: str) -> int:
    scale = {"K": 1 << 10, "M": 1 << 20}.get(text[-1:].upper(), 1)
    return int(text[:-1] if scale > 1 else text, 0) * scale


def layout() -> list[tuple]:
    """partitions_wg1200_dualboot.csv as gen_esp32part writes it: (label, type, subtype,
    offset, size, flags) for each entry."""
    rows = []
    for line in LAYOUT_CSV.read_text().splitlines():
        fields = [f.strip() for f in line.split("#", 1)[0].split(",")] + [""]
        if len(fields) < 6:
            continue
        label, ptype, subtype, offset, size, flags = fields[:6]
        ptype = TYPES[ptype] if ptype in TYPES else _number(ptype)
        names = SUBTYPES.get(ptype, {})
        subtype = names[subtype] if subtype in names else _number(subtype or "0x06")   # blank: undefined
        flags = sum(FLAGS[f.strip()] for f in flags.split(":") if f.strip())
        rows.append((label, ptype, subtype, _number(offset), _number(size), flags))
    return rows


def table_problem(table: bytes, installed: bool) -> str | None:
    """None if table is the dual-boot table or (unless installed) the stock one, entries
    compared whole, flags included, in any order; otherwise what it holds."""
    found, md5, entry = [], hashlib.md5(), b""
    for at in range(0, len(table), 32):
        entry = table[at:at + 32]
        if entry[:2] == b"\xaa\x50":
            ptype, subtype, offset, size = struct.unpack_from("<BBII", entry, 2)
            label = entry[12:28].split(b"\0", 1)[0].decode("ascii", "replace")
            found.append((label, ptype, subtype, offset, size, struct.unpack_from("<I", entry, 28)[0]))
            md5.update(entry)
        elif entry[:2] == b"\xeb\xeb" and entry[16:] == md5.digest():
            continue
        else:
            break   # the 0xFF end, or not a partition table
    full = layout()
    wanted = [full] if installed else [[p for p in full if p[0] != "muse_nvs"], full]
    if entry == b"\xff" * 32 and sorted(found) in [sorted(w) for w in wanted]:
        return None
    shown = ", ".join(f"{p[0]} {p[3]:#x}+{p[4]:#x}" for p in found) if entry == b"\xff" * 32 else ""
    return "found: " + (shown or "no valid partition table")


# ---- otadata and app headers --------------------------------------------------------------

def _otadata_entry(seq: int) -> bytes:
    crc = binascii.crc32(struct.pack("<I", seq), 0xFFFFFFFF) & 0xFFFFFFFF
    return struct.pack("<I20sII", seq, b"\xff" * 20, 2, crc).ljust(0x1000, b"\xff")   # state 2: VALID


def otadata_for(slot: str) -> bytes:
    """Two otadata sectors that boot slot ("ota_0", "ota_1", or "factory": erased)."""
    return {"factory": b"\xff" * OTADATA_SIZE, "ota_0": _otadata_entry(3) + _otadata_entry(2),
            "ota_1": _otadata_entry(1) + _otadata_entry(2)}[slot]


def active_slot(data: bytes) -> str:
    """The slot otadata boots, as the bootloader picks it: the valid entry (CRC, not
    INVALID or ABORTED) with the highest sequence number; none: factory."""
    best = None
    for at in (0x0000, 0x1000):
        seq, _, state, crc = struct.unpack_from("<I20sII", data, at)
        valid = seq != 0xFFFFFFFF and crc == binascii.crc32(struct.pack("<I", seq), 0xFFFFFFFF) & 0xFFFFFFFF
        if valid and state not in (3, 4) and (best is None or seq > best):
            best = seq
    return "factory" if best is None else f"ota_{(best - 1) % 2}"


def image_length(image: bytes) -> int:
    """How long the ESP-IDF app image at the start of image is, through its checksum
    byte and the SHA-256 appended if its header says so, as its header and segment
    headers say (it may run past image)."""
    if len(image) < 24 or image[0] != 0xE9:
        return 0
    at = 24
    for _ in range(image[1]):
        if at + 8 > len(image):
            return at + 8
        at += 8 + struct.unpack_from("<I", image, at + 4)[0]
    return at + 15 - at % 16 + 1 + (32 if image[23] else 0)   # padding, checksum byte, SHA-256


def signature_at(image: bytes) -> int:
    """Where the signature sector after the app image at the start of image begins."""
    return -(-image_length(image) // SIGNATURE_ALIGN) * SIGNATURE_ALIGN


def signature_problem(image: bytes) -> str | None:
    """None if a whole Secure Boot V2 signature sector (RSA, as the ESP32-S3 signs)
    follows the app image: all 4 KB of it, its first block and any other it holds each
    with magic 0xE7, version 2, the SHA-256 of everything before the sector and its CRC,
    unused ones erased. This checks the blocks are all there, not the signatures, which
    take the unit's key (it may trust any one of them); NO_SIGNATURE if the sector is
    erased or absent."""
    at = signature_at(image)
    blocks = [image[at + n * SIGNATURE_BLOCK:at + (n + 1) * SIGNATURE_BLOCK] for n in range(SIGNATURE_BLOCKS)]
    if not any(block.strip(b"\xff") for block in blocks):
        return NO_SIGNATURE
    if not blocks[0].strip(b"\xff"):
        return "its first signature block is erased, but not the rest of its signature sector"
    # The signer writes the whole sector: one cut short may have lost a later key's block.
    if len(image) < at + SIGNATURE_ALIGN:
        return (f"its signature blocks are cut short ({len(image) - at} of the {SIGNATURE_ALIGN} bytes "
                "of their sector)")
    digest = hashlib.sha256(image[:at]).digest()
    for n, block in enumerate(blocks):
        which = "its signature block" if n == 0 else f"its signature block {n + 1}"
        if not block.strip(b"\xff"):
            continue   # an unused one
        if len(block) < SIGNATURE_BLOCK:
            return f"{which} is cut short ({len(block)} of {SIGNATURE_BLOCK} bytes)"
        if block[0] != 0xE7 or block[1] != 2:
            return f"{which} isn't a Secure Boot V2 RSA block"
        if struct.unpack_from("<I", block, SIGNATURE_CRC_AT)[0] != binascii.crc32(block[:SIGNATURE_CRC_AT]):
            return f"{which} is incomplete or damaged (its CRC doesn't match)"
        if block[SIGNATURE_CRC_AT + 4:] != bytes(SIGNATURE_BLOCK - SIGNATURE_CRC_AT - 4):
            return f"{which} is incomplete (its padding after the CRC isn't written)"
        if block[4:36] != digest:
            return f"{which} is for other contents"
    return None


def completeness_problem(image: bytes, signature_required: bool = True) -> str | None:
    """None if the ESP-IDF app image at the start of image is all there: its segments,
    its checksum, the SHA-256 its header says is appended, then a whole signature block
    (without signature_required it may have none, but never part of one)."""
    hashed = image[23] != 0   # as ESP-IDF reads hash_appended
    end = image_length(image)
    if end > len(image):
        return f"it is cut short ({len(image)} of {end} bytes)"
    checksum, at = 0xEF, 24
    for _ in range(image[1]):
        size = struct.unpack_from("<I", image, at + 4)[0]
        checksum ^= functools.reduce(operator.xor, image[at + 8:at + 8 + size], 0)
        at += 8 + size
    if image[end - 1 - (32 if hashed else 0)] != checksum:
        return "its checksum doesn't match its segments"
    if hashed and image[end - 32:end] != hashlib.sha256(image[:end - 32]).digest():
        return "its SHA-256 doesn't match its contents"
    problem = signature_problem(image)
    if problem and (signature_required or problem != NO_SIGNATURE):
        return problem
    return None


def image_problem(image: bytes) -> str | None:
    """None if image starts with a whole Muse Gadget app image for the ESP32-S3 that
    fits ota_1: segments, checksum and appended SHA-256 all there and matching, then a
    whole signature block (the WG1200's app stops at startup without one)."""
    if not HEADER_SIZE <= len(image) <= APP_SIZE:
        return f"it is {len(image)} bytes; a Muse Gadget image for ota_1 is {HEADER_SIZE:#x} to {APP_SIZE:#x}"
    project = app_project(image)
    if project != MUSE_PROJECT:
        return f"its header names {project or 'no app'}, not {MUSE_PROJECT}"
    if struct.unpack_from("<H", image, 12)[0] != ESP32_S3_CHIP_ID:
        return "it isn't built for the ESP32-S3"
    if image[23] == 0:
        return "it has no appended SHA-256"
    return completeness_problem(image)


def app_project(header: bytes) -> str:
    """The project name in an app image's esp_app_desc_t, printable; "" if it isn't one."""
    if len(header) < 0x70 or header[0] != 0xE9 or struct.unpack_from("<I", header, 0x20)[0] != 0xABCD5432:
        return ""
    return "".join(chr(c) if 0x20 < c < 0x7F else "?" for c in header[0x50:0x70].split(b"\0", 1)[0])


# ---- Backups -------------------------------------------------------------------------------

def write_sums(directory: Path) -> None:
    """SHA256SUMS for the backup's own files (the regions and mac.txt)."""
    names = sorted(n for n in os.listdir(directory) if n.endswith(".bin") or n == "mac.txt")
    (directory / "SHA256SUMS").write_text("".join(
        f"{hashlib.sha256((directory / n).read_bytes()).hexdigest()}  {n}\n" for n in names))


def backup_problem(directory: Path, mac: str, table: bytes, otadata: bytes,
                   new_table: bytes = b"", new_otadata: bytes = b"") -> str | None:
    """None if directory is a complete backup of this chip whose table and otadata are the
    unit's now (ota_1 is checked on the unit), else why not. A unit an install stopped
    partway may already hold new_table there, and after it new_otadata (install writes
    the table first): its backup still counts."""
    try:
        listed = {}
        for line in (directory / "SHA256SUMS").read_text().splitlines():
            digest, name = line.split("  ", 1)
            listed[name] = digest
        for name, digest in listed.items():
            if "/" in name or "\\" in name or hashlib.sha256((directory / name).read_bytes()).hexdigest() != digest:
                return f"{name} doesn't match SHA256SUMS"
        for name, size in BACKUP_NEEDS.items():
            if name not in listed or (directory / name).stat().st_size != size:
                return f"no {name}"
    except (OSError, ValueError) as e:
        return f"no complete SHA256SUMS ({e.__class__.__name__})"
    if (directory / "mac.txt").read_text() != mac + "\n":
        return "it is another chip's (its mac.txt differs)"
    # What install writes reads back padded with erased bytes to its region.
    started = bool(new_table) and table == new_table.ljust(TABLE_SIZE, b"\xff")
    for name, now, new in (("partition-table.bin", table, started),
                           ("otadata.bin", otadata, started and bool(new_otadata) and otadata == new_otadata)):
        if (directory / name).read_bytes() != now and not new:
            return f"its {name} isn't the unit's now"
    return None


# ---- The unit, over one connection ---------------------------------------------------------

class Unit:
    """One esptool connection to an ESP32-S3 in download mode, running esptool's stub."""

    def __init__(self, port: str, baud: int):
        from esptool.cmds import attach_flash, detect_chip, run_stub
        from esptool.loader import ESPLoader
        self.port = port
        self.restarted = False
        self.partly_written = False
        try:
            # As esptool connects: at the ROM loader's baud, or BAUD if that is lower.
            self.esp = detect_chip(port, min(baud, ESPLoader.ESP_ROM_BAUD), "default-reset")
        except Exception as e:   # esptool's FatalError, serial errors
            raise Stop(f"could not connect to {port} ({e})") from e
        try:
            if self.esp.CHIP_NAME != "ESP32-S3":
                raise Stop(f"the board on {port} is an {self.esp.CHIP_NAME}, not the WG1200's ESP32-S3")
            # The stub, as esptool's command line runs it: the ROM loader reads flash
            # 64 bytes per command, if at all.
            self.esp = run_stub(self.esp)
            if baud > ESPLoader.ESP_ROM_BAUD:
                self.esp.change_baud(baud)
            attach_flash(self.esp)
            # esptool reopens the port and writes again after a lost connection;
            # whatever answers on the reopened port wasn't checked: fail instead.
            self.esp.WRITE_FLASH_ATTEMPTS = 1
        except Stop:
            self.close()
            raise
        except Exception as e:
            self.close()
            raise Stop(f"could not set up {port} ({e})") from e

    def read(self, offset: int, size: int, what: str) -> bytes:
        """size bytes at offset, all of them."""
        from esptool.cmds import read_flash
        try:
            data = read_flash(self.esp, offset, size, no_progress=True)
        except Exception as e:
            raise Stop(f"could not read {what} ({offset:#08x}) on {self.port} ({e})") from e
        if data is None or len(data) != size:
            raise Stop(f"could not read {what} ({offset:#08x}) on {self.port} (short read)")
        return data

    def mac(self) -> str:
        """The chip's base MAC address, aa:bb:cc:dd:ee:ff."""
        try:
            mac = self.esp.read_mac("BASE_MAC")
        except Exception as e:
            raise Stop(f"could not read the MAC address on {self.port} ({e})") from e
        if not mac or len(mac) != 6:
            raise Stop(f"could not read the MAC address on {self.port}")
        return ":".join(f"{b:02x}" for b in mac)

    def md5(self, offset: int, size: int) -> str:
        try:
            return str(self.esp.flash_md5sum(offset, size)).lower()
        except Exception as e:
            raise Stop(f"could not check {offset:#08x} on {self.port} ({e})") from e

    def write(self, regions: list[tuple[int, bytes | str]]) -> None:
        """Writes the regions, then restarts the unit. A failure here can leave them partly written."""
        from esptool.cmds import reset_chip, write_flash
        # Until the write returns, the unit is left in download mode if anything stops it
        # (an error, Ctrl-C), as esptool leaves it: a restart would boot the half-done flash.
        self.partly_written = True
        try:
            write_flash(self.esp, regions)
            self.partly_written = False
            reset_chip(self.esp, "hard-reset")
            self.restarted = True
        except Exception as e:
            raise Stop(f"writing to {self.port} failed partway ({e}); run the command again", written=True) from e

    def close(self) -> None:
        """Restarts the unit out of download mode (unless a write did, or failed partway)
        and lets the port go."""
        from esptool.cmds import reset_chip
        try:
            if not self.restarted and not self.partly_written:
                reset_chip(self.esp, "hard-reset")
        except Exception:
            pass
        try:
            self.esp.__exit__(None, None, None)
        except Exception:
            pass

    def read_image(self, offset: int, what: str) -> bytes:
        """The app image at offset, read whole as its segment headers say, with its
        signature sector (at most ota_1's size; image_problem says if it is cut short)."""
        image = self.read(offset, HEADER_SIZE, what)
        while (end := image_length(image)) > len(image) and len(image) < APP_SIZE:
            image += self.read(offset + len(image), min(end, APP_SIZE) - len(image), what)
        if image_length(image) <= len(image):
            end = min(signature_at(image) + SIGNATURE_ALIGN, APP_SIZE)
            if end > len(image):
                image += self.read(offset + len(image), end - len(image), what)
        return image

    def check_layout(self, installed: bool = False) -> bytes:
        table = self.read(TABLE_AT, TABLE_SIZE, "the partition table")
        problem = table_problem(table, installed)
        if problem:
            print(problem, file=sys.stderr)
            if installed:
                raise Stop(f"the board on {self.port} has no WG1200 dual-boot partition table "
                           "(not a WG1200, or Muse isn't installed on it)")
            raise Stop(f"the board on {self.port} has no WG1200 partition table. With several boards "
                       "attached, pass the WG1200's port")
        return table


# ---- Commands --------------------------------------------------------------------------------

def check_backup_dir(backup_dir: Path) -> None:
    """Backups hold the unit's private certificate, NVS and NVS key: never in the
    checkout, which gets committed, copied and shared."""
    if backup_dir.resolve().is_relative_to(CHECKOUT):
        raise Stop(f"BACKUP_DIR {backup_dir} is inside the checkout; keep the unit's backup outside it "
                   "(default: ~/.local/share/muse-gadgets/wg1200-backups)")


def backup(unit: Unit, backup_dir: Path) -> None:
    unit.check_layout()
    backup_dir.mkdir(parents=True, exist_ok=True)
    backup_dir.chmod(0o700)
    # A new directory each time, so no backup replaces another unit's or an earlier one;
    # it keeps its .partial suffix until every read succeeded.
    saved = backup_dir / datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    partial = saved.with_name(saved.name + ".partial")
    if saved.exists() or partial.exists():
        raise Stop("a backup from this second exists; run the backup again")
    partial.mkdir()
    print(f"Backing up WG1200 identity and boot partitions from {unit.port} to {saved}...")
    (partial / "mac.txt").write_text(unit.mac() + "\n")   # the chip: install takes only its backups
    for offset, size, name in BACKUP_REGIONS:
        try:
            data = unit.read(offset, size, name)
        except Stop as e:
            raise Stop(f"{e}; incomplete backup left in {partial}", written=True) from e
        (partial / name).write_bytes(data)
    write_sums(partial)
    partial.rename(saved)
    print(f"Backup saved in {saved}")


def verified_backup(unit: Unit, backup_dir: Path, table: bytes, otadata: bytes, new_table: bytes) -> Path | None:
    """The newest backup of this chip holding everything install writes as the unit holds
    it now (its ota_1 checked on the unit), or as an install that stopped partway left it,
    or None."""
    mac = unit.mac()
    candidates = sorted((d for d in backup_dir.glob("*") if d.is_dir() and not d.name.endswith(".partial")),
                        key=lambda d: d.name, reverse=True) if backup_dir.is_dir() else []
    ota_1 = None   # the unit's ota_1 MD5, read once
    for directory in candidates:
        problem = backup_problem(directory, mac, table, otadata, new_table, otadata_for("ota_1"))
        if problem is None:
            ota_1 = ota_1 or unit.md5(OTA_1_AT, APP_SIZE)
            if ota_1 == hashlib.md5((directory / "ota_1.bin").read_bytes()).hexdigest():
                return directory
            problem = "the unit's ota_1 doesn't match its ota_1.bin"
        print(f"Not using backup {directory}: {problem}.", file=sys.stderr)
    return None


def read_install_files(table_file: Path, image_file: Path) -> tuple[bytes, bytes]:
    """The dual-boot table and the app image, read once: these bytes are checked and written."""
    new_table, image = table_file.read_bytes(), image_file.read_bytes()
    if len(new_table) > TABLE_SIZE or table_problem(new_table, installed=True):
        raise Stop(f"{table_file} isn't the WG1200 dual-boot table, or is longer than its 4 KB sector")
    problem = image_problem(image)
    if problem:
        raise Stop(f"{image_file} isn't a Muse Gadget image for the WG1200: {problem}")
    return new_table, image


def install(unit: Unit, new_table: bytes, image: bytes, backup_dir: Path, script: str) -> None:
    table = unit.check_layout()
    # What the unit boots now, and what install would overwrite in ota_1.
    otadata = unit.read(OTADATA_AT, OTADATA_SIZE, "otadata")
    active = active_slot(otadata)
    project = app_project(unit.read(OTA_1_AT, HEADER_SIZE, "ota_1's image header"))
    print(f"The unit boots {active}; ota_1 holds {project or 'no app image'}.")
    # Only another app image in ota_1 needs a backup: Muse is rewritten, and a slot with
    # no valid image header (erased or torn by an install or update that stopped) holds
    # nothing that boots.
    if not project:
        print("ota_1 has no valid image header: nothing there to back up.")
    elif project != MUSE_PROJECT:
        if active == "ota_1":
            print(f"The unit runs {project or 'its firmware'} from ota_1: install replaces it with Muse, "
                  "and boot-weatherxm then boots ota_0 or factory.")
        found = verified_backup(unit, backup_dir, table, otadata, new_table)
        if found is None:
            raise Stop(f"install overwrites ota_1 ({project or 'no app image'}), and no backup in {backup_dir} "
                       "holds this unit's ota_1, otadata and partition table as they are now. "
                       f"Run '{script} backup' first")
        print(f"Backup of everything install writes, checked against the unit: {found}")
    print("Installing dual-boot partition table (0xC000), Muse -> ota_1 (0x820000), and otadata -> ota_1 "
          f"(0x13000, last) on {unit.port}...")
    unit.write([(TABLE_AT, new_table), (OTA_1_AT, image), (OTADATA_AT, otadata_for("ota_1"))])
    print("Muse Gadget installed in ota_1 (0x820000); WeatherXM partitions (factory, ota_0, certs, NVS) untouched.")


def boot_weatherxm(unit: Unit) -> None:
    unit.check_layout()
    # This unit's ota_0 header, read now and whole: WeatherXM's image there boots ota_0,
    # anything else factory.
    project = app_project(unit.read(OTA_0_AT, HEADER_SIZE, "ota_0's image header")).lower()
    slot = "ota_0" if project.startswith(("wg1", "weatherxm", "wxm")) else "factory"
    unit.write([(OTADATA_AT, otadata_for(slot))])
    print(f"WG1200 boot selector switched to WeatherXM ({slot}).")


def boot_muse(unit: Unit) -> None:
    unit.check_layout(installed=True)
    # The whole image, checked as install checks its file: a header alone doesn't boot.
    problem = image_problem(unit.read_image(OTA_1_AT, "ota_1's image"))
    if problem:
        raise Stop(f"ota_1 doesn't hold a whole Muse Gadget image ({problem}); install it first")
    unit.write([(OTADATA_AT, otadata_for("ota_1"))])
    print("WG1200 boot selector switched to Muse Gadget (ota_1).")


def main(argv: list[str]) -> int:
    if len(argv) < 2:
        print(__doc__, file=sys.stderr)
        return 2
    command, args = argv[1], argv[2:]
    if command == "check-table":
        problem = table_problem(Path(args[0]).read_bytes(), installed=args[1:] == ["installed"])
        if problem:
            print(problem, file=sys.stderr)
        return 1 if problem else 0
    unit = None
    try:
        if command == "backup":
            check_backup_dir(Path(args[2]))
        elif command == "install":
            files = read_install_files(Path(args[2]), Path(args[3]))
        elif command not in ("boot-weatherxm", "boot-muse"):
            raise Stop(f"no command {command}")
        unit = Unit(args[0], int(args[1]))
        if command == "backup":
            backup(unit, Path(args[2]))
        elif command == "install":
            install(unit, *files, Path(args[4]), os.environ.get("WG1200_SCRIPT", "wg1200_dualboot.sh"))
        elif command == "boot-weatherxm":
            boot_weatherxm(unit)
        else:
            boot_muse(unit)
    except Stop as e:
        print(f"Error: {e}{'' if e.written else '; nothing written'}.", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        written = unit is not None and unit.partly_written
        print(f"Interrupted{'; the unit may be partly written: run the command again' if written else ''}.",
              file=sys.stderr)
        return 130
    finally:
        if unit is not None:
            unit.close()
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
