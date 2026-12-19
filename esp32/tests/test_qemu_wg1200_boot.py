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

"""Host test for tools/qemu_wg1200_boot.py: the flash image it composes for the
emulated WG1200 and what it makes of a boot log. No QEMU and no ESP-IDF: the
bootloader and the app are made here, and the logs are the lines a WG1200 build
prints in Espressif's ESP32-S3 QEMU."""

from __future__ import annotations

import binascii
import hashlib
import importlib.util
import io
import os
import struct
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "tools/qemu_wg1200_boot.py"

spec = importlib.util.spec_from_file_location("qemu_wg1200_boot", SCRIPT)
boot = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = boot       # dataclasses look the module up by name
spec.loader.exec_module(boot)

TYPES = {"app": 0x00, "data": 0x01}
SUBTYPES = {
    0x00: {"factory": 0x00, "ota_0": 0x10, "ota_1": 0x11},
    0x01: {"ota": 0x00, "phy": 0x01, "nvs": 0x02, "nvs_keys": 0x04, "spiffs": 0x82},
}


def number(text: str) -> int:
    scale = {"K": 1 << 10, "M": 1 << 20}.get(text[-1:].upper(), 1)
    return int(text[:-1] if scale > 1 else text, 0) * scale


def table_from_csv(path: Path = ROOT / "partitions_wg1200_dualboot.csv", md5: bool = True) -> bytes:
    """The binary partition table gen_esp32part makes of the WG1200's CSV."""
    out = b""
    for line in path.read_text().splitlines():
        fields = [f.strip() for f in line.split("#", 1)[0].split(",")]
        if len(fields) < 5:
            continue
        label, ptype, subtype, offset, size = fields[:5]
        ptype = TYPES[ptype] if ptype in TYPES else number(ptype)
        names = SUBTYPES.get(ptype, {})
        subtype = names[subtype] if subtype in names else number(subtype)
        out += struct.pack("<2sBBII16sI", b"\xaa\x50", ptype, subtype, number(offset), number(size),
                           label.encode(), 0)
    if md5:
        out += b"\xeb\xeb" + b"\xff" * 14 + hashlib.md5(out).digest()
    return out + b"\xff" * (0xC00 - len(out))


def app_image(signed: bool, version: str = "1.0.0+g0badc0de", chip: int = 9, hashed: bool = True,
              size: int = 1024, keys: int = 1) -> bytes:
    """A small ESP32-S3 app image: one segment that opens with esp_app_desc_t,
    the checksum, the SHA-256 (hashed) and, signed, a Secure Boot V2 signature sector."""
    desc = struct.pack("<II8s32s32s16s16s32s", 0xABCD5432, 0, b"", version.encode(), b"muse-gadget",
                       b"12:00:00", b"Dec  8 2026", b"v6.0.3")
    segment = desc + b"\0" * (256 - len(desc)) + b"\xa5" * size
    header = bytes([0xE9, 1, 0x02, 0x4F]) + struct.pack("<I", 0x40378000) + b"\xee" + b"\0" * 3 + \
        struct.pack("<H", chip) + b"\0" * 9 + (b"\x01" if hashed else b"\x00")
    assert len(header) == 24
    image = header + struct.pack("<II", 0x3C000020, len(segment)) + segment
    checksum = 0xEF
    for byte in segment:
        checksum ^= byte
    image += b"\0" * (15 - len(image) % 16) + bytes([checksum])   # the checksum closes a 16-byte block
    if hashed:
        image += hashlib.sha256(image).digest()
    if signed:
        image += b"\xff" * (-len(image) % 0x1000)
        # An RSA block per key: magic, version 2, the digest of what precedes the sector,
        # key and signature, CRC.
        blocks = b""
        for n in range(keys):
            block = bytes([0xE7, 0x02, 0, 0]) + hashlib.sha256(image).digest() + bytes([0x5a + n]) * 1160
            blocks += block + struct.pack("<I", binascii.crc32(block) & 0xFFFFFFFF) + b"\0" * 16
        image += blocks + b"\xff" * (0x1000 - len(blocks))
    return image


BOOTLOADER = b"\xe9" + b"\x42" * 22303        # as long as a WG1200 build's (22 KB)

# What a WG1200 build prints on UART0 in QEMU, in order.
ROM = ["ESP-ROM:esp32s3-20210327", "Build:Mar 27 2021", "rst:0x1 (POWERON),boot:0x4 (SPI_FLASH_BOOT)",
       "entry 0x403c894c"]
BOOTLOADER_LOG = [
    "I (13) boot: ESP-IDF v6.0.3 2nd stage bootloader",
    "I (22) boot: Partition Table:",
    "I (22) boot: ## Label            Usage          Type ST Offset   Length",
    "I (22) boot:  2 otadata          OTA data         01 00 00013000 00002000",
    "I (23) boot:  5 ota_0            OTA app          00 10 00420000 00400000",
    "I (23) boot:  6 ota_1            OTA app          00 11 00820000 00400000",
    "I (24) boot:  9 muse_nvs         WiFi data        01 02 00f21000 00010000",
    "I (24) boot: End of partition table",
]
LOADED = ["I (25) esp_image: segment 0: paddr=00820020 vaddr=3c180020 size=69698h (431768) map",
          "I (166) boot: Loaded app from partition at offset 0x820000"]
APP_START = ["I (184) esp_psram: Found 8MB PSRAM device", "I (197) app_init: Application information:",
             "I (197) app_init: Project name:     muse-gadget", "I (197) app_init: App version:      1.0.0+g0badc0de"]
APP_MAIN = ["I (230) main_task: Started on CPU0", "I (240) main_task: Calling app_main()",
            "I (250) link.main: Muse Gadget starting"]
MUSE_INIT = ["I (300) muse: board: WeatherXM WG1200"]
NO_HARDWARE = [
    "E (360) board_wg1200: init(455): PCA9535 probe",
    "ESP_ERROR_CHECK failed: esp_err_t 0x107 (ESP_ERR_TIMEOUT) at 0x4200a1b2",
    "abort() was called at PC 0x40381234 on core 0",
    "Backtrace: 0x40388dad:0x3fceb150 0x40388d79:0x3fceb170",
    "Rebooting...",
]
FULL = ROM + BOOTLOADER_LOG + LOADED + APP_START + APP_MAIN + MUSE_INIT + NO_HARDWARE
# The hardware build in QEMU: the app can't read its own image back from flash,
# so the startup's look for its own signature stops it before app_main.
HARDWARE_BUILD_IN_QEMU = ROM + BOOTLOADER_LOG + LOADED + APP_START + [
    "E (199) secure_boot_v2: Error reading metadata from running app (err=0x2002)",
    "E (199) secure_boot_v2: No signatures were found for the running app",
    "E (200) secure_boot: This app is not signed, but check signature on update is enabled in config. "
    "It won't be possible to verify any update.",
    "abort() was called at PC 0x42005438 on core 0",
    "Rebooting...",
]


def log_of(lines: list[str]) -> str:
    return "\r\n".join(lines) + "\r\n"


class PartitionTableTest(unittest.TestCase):
    def test_reads_the_dualboot_table(self) -> None:
        parts = boot.parse_partition_table(table_from_csv())
        self.assertEqual([p.label for p in parts],
                         ["esp_secure_cert", "nvs", "otadata", "phy_init", "factory", "ota_0", "ota_1", "nvs_key",
                          "spiffs", "muse_nvs"])
        ota_1 = boot.find_partition(parts, "ota_1")
        self.assertEqual((ota_1.type, ota_1.subtype, ota_1.offset, ota_1.size), (0x00, 0x11, 0x820000, 0x400000))
        otadata = boot.find_partition(parts, "otadata")
        self.assertEqual((otadata.offset, otadata.size), (0x13000, 0x2000))

    def test_refuses_a_table_whose_md5_is_wrong(self) -> None:
        table = bytearray(table_from_csv())
        table[4] ^= 0x01    # one bit of the first entry's offset
        with self.assertRaisesRegex(boot.BootError, "MD5"):
            boot.parse_partition_table(bytes(table))

    def test_refuses_what_is_not_a_table(self) -> None:
        with self.assertRaisesRegex(boot.BootError, "no entries"):
            boot.parse_partition_table(b"\xff" * 0xC00)

    def test_names_a_missing_partition(self) -> None:
        with self.assertRaisesRegex(boot.BootError, "no `ota_7` partition"):
            boot.find_partition(boot.parse_partition_table(table_from_csv()), "ota_7")


class OtadataTest(unittest.TestCase):
    def test_slot_1_is_what_dualboot_install_writes(self) -> None:
        data = boot.make_otadata(1)
        self.assertEqual(len(data), 0x2000)
        for at, seq in ((0, 1), (0x1000, 2)):
            got_seq, label, state, crc = struct.unpack_from("<I20sII", data, at)
            self.assertEqual((got_seq, label, state), (seq, b"\xff" * 20, 2))
            self.assertEqual(crc, binascii.crc32(struct.pack("<I", seq), 0xFFFFFFFF) & 0xFFFFFFFF)
            self.assertEqual(data[at + 32:at + 0x1000], b"\xff" * (0x1000 - 32))

    def test_every_slot_is_byte_for_byte_wg1200_dualboots(self) -> None:
        # The selectors tools/wg1200_dualboot.sh writes (tools/wg1200_unit.py's otadata_for).
        unit_spec = importlib.util.spec_from_file_location("wg1200_unit", ROOT / "tools/wg1200_unit.py")
        unit = importlib.util.module_from_spec(unit_spec)
        unit_spec.loader.exec_module(unit)
        for slot, name in ((1, "ota_1"), (0, "ota_0"), (-1, "factory")):
            self.assertEqual(boot.make_otadata(slot), unit.otadata_for(name), f"slot {slot}")

    def test_the_bootloader_would_pick_the_slot_asked_for(self) -> None:
        self.assertEqual(boot.otadata_slot(boot.make_otadata(1)), 1)    # ota_1: Muse
        self.assertEqual(boot.otadata_slot(boot.make_otadata(0)), 0)    # ota_0: WeatherXM
        self.assertEqual(boot.otadata_slot(boot.make_otadata(-1)), -1)  # blank: factory

    def test_an_invalid_or_aborted_entry_does_not_count(self) -> None:
        # ESP-IDF's bootloader skips a CRC-correct record marked invalid or aborted.
        for state in (3, 4):
            data = bytearray(boot.make_otadata(1))
            struct.pack_into("<I", data, 0x1000 + 24, state)    # sequence 2's state
            self.assertEqual(boot.otadata_slot(bytes(data)), 0)

    def test_a_valid_sequence_zero_counts(self) -> None:
        # The bootloader's (0 - 1) % 2 in uint32_t is ota_1, beside an invalid sequence 2.
        def entry(seq: int, state: int) -> bytes:
            crc = binascii.crc32(struct.pack("<I", seq), 0xFFFFFFFF) & 0xFFFFFFFF
            head = struct.pack("<I20sII", seq, b"\xff" * 20, state, crc)
            return head + b"\xff" * (boot.SECTOR - len(head))
        self.assertEqual(boot.otadata_slot(entry(0, 2) + entry(2, 3)), 1)
        self.assertEqual(boot.otadata_slot(entry(0, 2) + b"\xff" * boot.SECTOR), 1)

    def test_short_otadata_is_refused(self) -> None:
        with self.assertRaisesRegex(boot.BootError, "shorter than its two"):
            boot.otadata_slot(boot.make_otadata(1)[:0x1010])

    def test_a_damaged_entry_does_not_count(self) -> None:
        data = bytearray(boot.make_otadata(1))
        data[0x1000] ^= 0xFF        # sequence 2's entry: its CRC no longer matches
        self.assertEqual(boot.otadata_slot(bytes(data)), 0)     # sequence 1 alone: ota_0


class AppImageTest(unittest.TestCase):
    def test_reads_the_description(self) -> None:
        info = boot.inspect_app(app_image(signed=False))
        self.assertEqual((info.project, info.version, info.idf), ("muse-gadget", "1.0.0+g0badc0de", "v6.0.3"))

    def test_tells_signed_from_unsigned(self) -> None:
        unsigned, signed = app_image(signed=False), app_image(signed=True)
        self.assertFalse(boot.inspect_app(unsigned).signed)
        self.assertTrue(boot.inspect_app(signed).signed)
        self.assertEqual(boot.inspect_app(signed).image_len, len(unsigned))
        self.assertEqual(signed[:len(unsigned)], unsigned)

    def test_inspects_any_whole_image_it_could_before(self) -> None:
        # Inspecting writes nothing: an image without an appended SHA-256, or bigger
        # than ota_1, is still read, as long as it is whole.
        unhashed = boot.inspect_app(app_image(signed=False, hashed=False))
        self.assertFalse(unhashed.signed)
        self.assertEqual(unhashed.project, "muse-gadget")
        self.assertTrue(boot.inspect_app(app_image(signed=True, hashed=False)).signed)
        self.assertTrue(boot.inspect_app(app_image(signed=True, size=0x400000)).signed)
        self.assertTrue(boot.inspect_app(app_image(signed=True, keys=2)).signed)
        # A header whose hash flag reads 3, not 1: ESP-IDF still appends and checks the SHA-256.
        with self.assertRaisesRegex(boot.BootError, "SHA-256"):
            image = bytearray(app_image(signed=False))
            image[23] = 3
            boot.inspect_app(bytes(image))
        with self.assertRaisesRegex(boot.BootError, "checksum"):
            image = bytearray(app_image(signed=False, hashed=False))
            image[300] ^= 1
            boot.inspect_app(bytes(image))

    def test_part_of_a_signature_block_is_refused(self) -> None:
        # A write cut in the image's last sector leaves part of its signature block, then
        # erased flash: the app stops at startup, so it is no image to boot or inspect.
        signed = app_image(signed=True)
        block_at = len(signed) - 0x1000
        cases = {
            "cut in the block": signed[:block_at + 600] + b"\xff" * (0x1000 - 600),
            "a file cut in the block": signed[:block_at + 600],
            "a changed byte": signed[:block_at + 100] + bytes([signed[block_at + 100] ^ 1]) + signed[block_at + 101:],
            "another image's block": app_image(signed=False, version="2.0.0").ljust(block_at, b"\xff") + signed[block_at:],
            # Signed with two keys: the unit may trust only the second.
            "its second block cut": app_image(signed=True, keys=2)[:block_at + 1216 + 600].ljust(len(signed), b"\xff"),
            "a file cut between its blocks": app_image(signed=True, keys=2)[:block_at + 1216],
            "cut after its first block's CRC": app_image(signed=True, keys=2)[:block_at + 1200].ljust(len(signed), b"\xff"),
            "its first block erased, not its second": (signed[:block_at] + b"\xff" * 1216
                                                       + app_image(signed=True, keys=2)[block_at + 1216:]),
        }
        for name, image in cases.items():
            with self.subTest(name):
                with self.assertRaisesRegex(boot.BootError, "signature block"):
                    boot.inspect_app(image)

    def test_refuses_another_chip_and_what_is_not_an_app(self) -> None:
        with self.assertRaisesRegex(boot.BootError, "ESP32-S3"):
            boot.inspect_app(app_image(signed=False, chip=5))
        with self.assertRaisesRegex(boot.BootError, "no ESP image header"):
            boot.inspect_app(b"\xff" * 4096)


class ComposeFlashTest(unittest.TestCase):
    def setUp(self) -> None:
        self.table = table_from_csv()
        self.app = app_image(signed=True)

    def test_each_file_is_where_the_wg1200_boots_it_from(self) -> None:
        flash, where = boot.compose_flash(BOOTLOADER, self.table, self.app)
        self.assertEqual(len(flash), 16 * 1024 * 1024)
        self.assertEqual(where, {
            "bootloader": (0x0, len(BOOTLOADER)),
            "partition table": (0xC000, len(self.table)),
            "otadata": (0x13000, 0x2000),
            "app (ota_1)": (0x820000, len(self.app)),
        })
        self.assertEqual(flash[:len(BOOTLOADER)], BOOTLOADER)
        self.assertEqual(flash[0xC000:0xC000 + len(self.table)], self.table)
        self.assertEqual(flash[0x13000:0x15000], boot.make_otadata(1))
        self.assertEqual(flash[0x820000:0x820000 + len(self.app)], self.app)

    def test_everything_else_is_erased_flash(self) -> None:
        flash, where = boot.compose_flash(BOOTLOADER, self.table, self.app)
        written = sum(size for _, size in where.values())
        self.assertEqual(flash.count(b"\xff"), len(flash) - written + self._ff_in_files())
        # WeatherXM's own partitions stay empty: nothing of a unit is in the image.
        for start, end in ((0xD000, 0x13000), (0x20000, 0x820000), (0xC20000, 0x1000000)):
            self.assertEqual(flash[start:end], b"\xff" * (end - start))

    def _ff_in_files(self) -> int:
        return sum(data.count(b"\xff") for data in (BOOTLOADER, self.table, boot.make_otadata(1), self.app))

    def test_refuses_a_bootloader_that_reaches_the_partition_table(self) -> None:
        with self.assertRaisesRegex(boot.BootError, "bootloader: 49153 bytes"):
            boot.compose_flash(b"\xe9" * 0xC001, self.table, self.app)

    def test_refuses_an_app_longer_than_ota_1(self) -> None:
        with self.assertRaisesRegex(boot.BootError, r"app \(ota_1\): 4194305 bytes"):
            boot.compose_flash(BOOTLOADER, self.table, b"\xe9" * (0x400000 + 1))

    def test_refuses_otadata_that_would_start_weatherxm(self) -> None:
        for slot in (0, -1):
            with self.assertRaisesRegex(boot.BootError, "does not select ota_1"):
                boot.compose_flash(BOOTLOADER, self.table, self.app, boot.make_otadata(slot))

    def test_refuses_the_stock_table(self) -> None:
        # WeatherXM's own table has otadata and ota_1 too; only the dual-boot one adds muse_nvs.
        with tempfile.TemporaryDirectory() as tmp:
            csv = Path(tmp) / "stock.csv"
            csv.write_text("\n".join(line for line in (ROOT / "partitions_wg1200_dualboot.csv").read_text().splitlines()
                                     if not line.startswith("muse_nvs")))
            with self.assertRaisesRegex(boot.BootError, "no `muse_nvs` partition"):
                boot.compose_flash(BOOTLOADER, table_from_csv(csv), self.app)

    def test_refuses_a_table_whose_ota_1_is_elsewhere(self) -> None:
        # As tools/wg1200_dualboot.sh does: ota_1 is the 4 MB at 0x820000.
        with tempfile.TemporaryDirectory() as tmp:
            csv = Path(tmp) / "moved.csv"
            csv.write_text((ROOT / "partitions_wg1200_dualboot.csv").read_text().replace(
                "ota_1,app,ota_1,0x820000,4M,", "ota_1,app,ota_1,0x820000,0x3F0000,"))
            with self.assertRaisesRegex(boot.BootError, "ota_1 is 0x3f0000 bytes at 0x820000"):
                boot.compose_flash(BOOTLOADER, table_from_csv(csv), self.app)

    def test_refuses_a_table_whose_ota_slots_swap_subtypes(self) -> None:
        # Same labels and places, but the bootloader's ota_1 would be the 0x420000 slot.
        with tempfile.TemporaryDirectory() as tmp:
            csv = Path(tmp) / "swapped.csv"
            csv.write_text((ROOT / "partitions_wg1200_dualboot.csv").read_text()
                           .replace("ota_0,app,ota_0,", "ota_0,app,ota_1,").replace("ota_1,app,ota_1,", "ota_1,app,ota_0,"))
            with self.assertRaisesRegex(boot.BootError, "ota_1 is .* \\(type 0x00/0x10\\)"):
                boot.compose_flash(BOOTLOADER, table_from_csv(csv), self.app)

    def test_refuses_a_table_without_ota_0(self) -> None:
        # The bootloader would count one OTA slot and read otadata's sequence 2 as slot 0.
        with tempfile.TemporaryDirectory() as tmp:
            csv = Path(tmp) / "no_ota0.csv"
            csv.write_text("\n".join(line for line in (ROOT / "partitions_wg1200_dualboot.csv").read_text().splitlines()
                                     if not line.startswith("ota_0,")))
            with self.assertRaisesRegex(boot.BootError, "not ota_0 and ota_1"):
                boot.compose_flash(BOOTLOADER, table_from_csv(csv), self.app)

    def test_refuses_a_table_with_a_third_ota_slot(self) -> None:
        # With three slots, a valid sequence 0 alone selects slot 0, not ota_1.
        with tempfile.TemporaryDirectory() as tmp:
            csv = Path(tmp) / "ota2.csv"
            csv.write_text((ROOT / "partitions_wg1200_dualboot.csv").read_text() + "ota_2,app,0x12,0xF31000,64K,\n")
            crc = binascii.crc32(struct.pack("<I", 0), 0xFFFFFFFF) & 0xFFFFFFFF
            head = struct.pack("<I20sII", 0, b"\xff" * 20, 2, crc)
            otadata = head + b"\xff" * (2 * boot.SECTOR - len(head))
            with self.assertRaisesRegex(boot.BootError, "not ota_0 and ota_1"):
                boot.compose_flash(BOOTLOADER, table_from_csv(csv), self.app, otadata)

    def test_refuses_a_table_whose_otadata_is_elsewhere(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            csv = Path(tmp) / "moved.csv"
            csv.write_text((ROOT / "partitions_wg1200_dualboot.csv").read_text().replace(
                "otadata,data,ota,0x13000,8K,", "otadata,data,ota,0x16000,8K,"))
            with self.assertRaisesRegex(boot.BootError, "otadata is 0x2000 bytes at 0x16000"):
                boot.compose_flash(BOOTLOADER, table_from_csv(csv), self.app)

    def test_refuses_a_table_whose_muse_nvs_is_elsewhere(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            csv = Path(tmp) / "moved.csv"
            csv.write_text((ROOT / "partitions_wg1200_dualboot.csv").read_text().replace(
                "muse_nvs,data,nvs,0xf21000,64K,", "muse_nvs,data,nvs,0xf31000,64K,"))
            with self.assertRaisesRegex(boot.BootError, "muse_nvs is 0x10000 bytes at 0xf31000"):
                boot.compose_flash(BOOTLOADER, table_from_csv(csv), self.app)

    def test_refuses_a_table_without_ota_1(self) -> None:
        other = b"".join(struct.pack("<2sBBII16sI", b"\xaa\x50", t, s, o, z, n, 0) for t, s, o, z, n in (
            (0x01, 0x02, 0x9000, 0x6000, b"nvs"), (0x01, 0x00, 0xF000, 0x2000, b"otadata"),
            (0x00, 0x10, 0x20000, 0x400000, b"ota_0")))
        with self.assertRaisesRegex(boot.BootError, "no `ota_1` partition"):
            boot.compose_flash(BOOTLOADER, other + b"\xff" * 32, self.app)

    def test_the_efuse_image_is_a_revision_0_3_chip(self) -> None:
        efuse = boot.make_efuse()
        self.assertEqual(len(efuse), 1024)
        self.assertEqual(efuse[38], 0x0C)
        self.assertEqual(efuse.count(0), 1023)


class BootLogTest(unittest.TestCase):
    def test_a_full_boot_reaches_muse_init(self) -> None:
        result = boot.check_boot_log(log_of(FULL))
        self.assertTrue(result.ok, result.failure)
        self.assertEqual(result.reached, ["rom", "bootloader", "app-loaded", "app-start", "app-main", "muse-init"])
        self.assertIn("no PCA9535", result.note)

    def test_monitor_timestamps_and_clock_timestamps(self) -> None:
        def stamped(lines: list[str]) -> list[str]:
            return [f"2026-12-09 10:00:00.{i:03d} {line}" for i, line in enumerate(lines)]
        self.assertTrue(boot.check_boot_log(log_of(stamped(FULL))).ok)
        # Boot 1 resets after muse-init without the stop; boot 2 can't lend it its own.
        two = ROM + BOOTLOADER_LOG + LOADED + APP_START + APP_MAIN + MUSE_INIT + ["Rebooting..."] + FULL
        self.assertFalse(boot.check_boot_log(log_of(stamped(two))).ok)
        self.assertNotIn("PCA9535 probe", boot.first_boot(log_of(stamped(two))))
        # Another ESP_ERROR_CHECK, named, under the same prefix.
        named = FULL[:-len(NO_HARDWARE)] + NO_HARDWARE[:2] + ["expression: muse_settings_init()"] + NO_HARDWARE[2:]
        self.assertFalse(boot.check_boot_log(log_of(stamped(named))).ok)
        # CONFIG_LOG_TIMESTAMP_SOURCE_SYSTEM prints a clock in the log line.
        clock = [line.replace("E (360) board_wg1200", "E (00:00:00.360) board_wg1200") for line in FULL]
        self.assertTrue(boot.check_boot_log(log_of(clock)).ok)

    def test_the_printed_table_follows_the_same_rules_as_composing(self) -> None:
        at = FULL.index(BOOTLOADER_LOG[6]) + 1      # after muse_nvs's row
        ota2 = FULL[:at] + ["I (24) boot: 10 ota_2            OTA app          00 12 00f31000 00010000"] + FULL[at:]
        result = boot.check_boot_log(log_of(ota2), "bootloader")
        self.assertFalse(result.ok)
        self.assertIn("not ota_0 and ota_1", result.failure)
        moved = [line.replace("01 00 00013000 00002000", "01 00 00016000 00002000") for line in FULL]
        self.assertFalse(boot.check_boot_log(log_of(moved), "bootloader").ok)

    def test_a_printed_label_is_its_whole_field(self) -> None:
        # The bootloader prints each label in a 16-character column; a label with a
        # space in it is another partition, as it is in the binary table.
        for row, label in ((BOOTLOADER_LOG[5], "ota_1"), (BOOTLOADER_LOG[6], "muse_nvs")):
            with self.subTest(label):
                renamed = row.replace(f" {label:<16} ", f" {label + ' old':<16} ")
                self.assertNotEqual(renamed, row)
                result = boot.check_boot_log(log_of([renamed if line == row else line for line in FULL]),
                                             "bootloader")
                self.assertFalse(result.ok)

    def test_a_fault_after_a_later_stop_still_fails_an_earlier_stage(self) -> None:
        corrupt = HARDWARE_BUILD_IN_QEMU[:-1] + ["Backtrace: 0x40388dad:0x3fceb150 |<-CORRUPTED", "Rebooting..."]
        result = boot.check_boot_log(log_of(corrupt), "app-start")
        self.assertFalse(result.ok)
        self.assertIn("CPU exception", result.failure)

    def test_the_hardware_build_passes_up_to_app_start_only(self) -> None:
        text = log_of(HARDWARE_BUILD_IN_QEMU)
        result = boot.check_boot_log(text, "app-start")
        self.assertTrue(result.ok, result.failure)
        self.assertIn("outside this check", result.note)
        later = boot.check_boot_log(text, "app-main")
        self.assertFalse(later.ok)
        self.assertIn("stopped after `app-start`", later.failure)

    def test_each_stage_can_be_the_one_asked_for(self) -> None:
        for count, stage in enumerate(boot.STAGE_NAMES, start=1):
            result = boot.check_boot_log(log_of(FULL), stage)
            self.assertTrue(result.ok, f"{stage}: {result.failure}")
            self.assertEqual(result.reached, boot.STAGE_NAMES[:count])

    def test_a_cpu_exception_fails_at_any_stage(self) -> None:
        fault = "Guru Meditation Error: Core  0 panic'ed (LoadProhibited). Exception was unhandled."
        for lines in (ROM + BOOTLOADER_LOG + [fault],
                      ROM + BOOTLOADER_LOG + LOADED + APP_START + APP_MAIN + [fault],
                      ROM + BOOTLOADER_LOG + LOADED + APP_START + APP_MAIN + MUSE_INIT + [fault]):
            for stage in ("bootloader", "muse-init"):
                result = boot.check_boot_log(log_of(lines), stage)
                self.assertFalse(result.ok, f"{stage} after {lines[-2]}")
                self.assertIn("CPU exception", result.failure)

    def test_an_abort_before_the_stage_fails(self) -> None:
        lines = ROM + BOOTLOADER_LOG + LOADED + APP_START + APP_MAIN + ["abort() was called at PC 0x42001234 on core 0"]
        result = boot.check_boot_log(log_of(lines))
        self.assertFalse(result.ok)
        self.assertIn("stopped after `app-main`", result.failure)

    def test_only_the_missing_hardware_stop_is_accepted_after_muse_init(self) -> None:
        other = FULL[:-len(NO_HARDWARE)] + ["assert failed: muse_ui_start muse_ui.c:812 (screen)", "Rebooting..."]
        result = boot.check_boot_log(log_of(other))
        self.assertFalse(result.ok)
        self.assertIn("not at the PCA9535 probe", result.failure)
        # The board found its expander, then something else stopped the boot.
        found = FULL[:-len(NO_HARDWARE)] + ["I (360) board_wg1200: PCA9535 detected at 0x20",
                                            "assert failed: wxm_boot_guard_init wxm_boot_mgr.c:90 (x)"]
        self.assertFalse(boot.check_boot_log(log_of(found)).ok)
        # The I2C bus could not be made (no memory): the probe never ran.
        no_bus = FULL[:-len(NO_HARDWARE)] + ["E (360) board_wg1200: init(450): I2C0 bus"] + NO_HARDWARE[1:]
        self.assertFalse(boot.check_boot_log(log_of(no_bus)).ok)
        # After the probe line, a stop other than board->init()'s ESP_ERROR_CHECK.
        then_other = FULL[:-len(NO_HARDWARE)] + [NO_HARDWARE[0], "assert failed: muse_ui_start muse_ui.c:812 (x)"]
        self.assertFalse(boot.check_boot_log(log_of(then_other)).ok)
        # Another ESP_ERROR_CHECK, in a build that names the expression.
        named = FULL[:-len(NO_HARDWARE)] + NO_HARDWARE[:2] + ['file: "./components/muse/muse_app.c" line 123',
                                                             "func: muse_app_start",
                                                             "expression: muse_settings_init()"] + NO_HARDWARE[2:]
        self.assertFalse(boot.check_boot_log(log_of(named)).ok)
        named[-len(NO_HARDWARE) + 2 - 1] = "expression: board->init()"
        self.assertTrue(boot.check_boot_log(log_of(named)).ok)
        # Muse picked the board and then nothing stopped it: a hang, or a cut log.
        hung = boot.check_boot_log(log_of(FULL[:-len(NO_HARDWARE)]))
        self.assertFalse(hung.ok)
        self.assertIn("never reached the stop at board init", hung.failure)
        # Cut after the check's header: no abort() yet, so not decided either.
        cut = FULL[:-len(NO_HARDWARE)] + NO_HARDWARE[:2]
        self.assertFalse(boot.check_boot_log(log_of(cut)).ok)
        self.assertFalse(boot.log_decides(log_of(cut), "muse-init"))
        # Another error from the check: not a probe that found nothing.
        bad_arg = [line.replace("0x107 (ESP_ERR_TIMEOUT)", "0x102 (ESP_ERR_INVALID_ARG)") for line in FULL]
        self.assertFalse(boot.check_boot_log(log_of(bad_arg)).ok)
        # A capture that opens at the bootloader: a restart after muse-init with
        # no stop ends that boot, whatever the next boot does.
        reset = BOOTLOADER_LOG + LOADED + APP_START + APP_MAIN + MUSE_INIT + FULL
        self.assertFalse(boot.check_boot_log(log_of(reset)).ok)
        # The saved log and the live wait end that boot at the same place.
        self.assertNotIn("PCA9535 probe", boot.first_boot(log_of(reset)))
        self.assertTrue(boot.log_decides(log_of(reset), "muse-init"))
        # A line still arriving is not read: "board->in" is not another expression.
        self.assertFalse(boot.log_decides(log_of(cut) + "expression: board->in", "muse-init"))
        # The expected stop, then a corrupted backtrace: a fault still fails.
        corrupt = FULL[:-2] + ["Backtrace: 0x40388dad:0x3fceb150 |<-CORRUPTED", "Rebooting..."]
        self.assertFalse(boot.check_boot_log(log_of(corrupt)).ok)
        # A second stop between the check and its abort().
        twice = cut + ["assert failed: muse_ui_start muse_ui.c:812 (x)"] + NO_HARDWARE[2:]
        self.assertFalse(boot.check_boot_log(log_of(twice)).ok)
        # Asked for an earlier stage, a later stop is outside the check.
        result = boot.check_boot_log(log_of(other), "app-main")
        self.assertTrue(result.ok)
        self.assertIn("outside this check", result.note)

    def test_a_boot_that_stalls_names_the_stage_it_missed(self) -> None:
        result = boot.check_boot_log(log_of(ROM + BOOTLOADER_LOG + LOADED))
        self.assertFalse(result.ok)
        self.assertEqual(result.reached, ["rom", "bootloader", "app-loaded"])
        self.assertIn("never reached `app-start`", result.failure)

    def test_a_bootloader_that_starts_weatherxm_instead_fails(self) -> None:
        lines = ROM + BOOTLOADER_LOG + ["I (166) boot: Loaded app from partition at offset 0x420000"] + APP_START
        result = boot.check_boot_log(log_of(lines), "app-loaded")
        self.assertFalse(result.ok)
        self.assertIn("never reached `app-loaded`", result.failure)

    def test_another_boards_partition_table_fails(self) -> None:
        lines = ROM + [BOOTLOADER_LOG[0], "I (23) boot:  3 ota_1            OTA app          00 11 00410000 003f0000"]
        result = boot.check_boot_log(log_of(lines), "bootloader")
        self.assertFalse(result.ok)
        self.assertEqual(result.reached, ["rom"])

    def test_a_saved_log_of_the_stock_table_fails(self) -> None:
        # WeatherXM's own table has ota_1 at 0x820000 too; only the dual-boot one has muse_nvs.
        stock = [line for line in FULL if "muse_nvs" not in line]
        result = boot.check_boot_log(log_of(stock), "bootloader")
        self.assertFalse(result.ok)
        self.assertEqual(result.reached, ["rom"])
        # muse_nvs is there, but ota_1 is not the 4 MB slot at 0x820000.
        moved = [line.replace("00820000 00400000", "00820000 003f0000") for line in FULL]
        self.assertFalse(boot.check_boot_log(log_of(moved), "bootloader").ok)
        # Rows from an earlier boot's table don't count for this boot's.
        borrowed = [BOOTLOADER_LOG[6]] + ROM + [line for line in FULL[len(ROM):] if "muse_nvs" not in line]
        self.assertFalse(boot.check_boot_log(log_of(borrowed), "bootloader").ok)
        # Log colours (CONFIG_LOG_COLORS) don't hide a row or the probe line.
        coloured = [f"\x1b[0;32m{line}\x1b[0m" if line.startswith(("I (", "E (")) else line for line in FULL]
        self.assertTrue(boot.check_boot_log(log_of(coloured)).ok)
        # The bootloader prints the rows in the table's order, whatever it is.
        at = FULL.index(BOOTLOADER_LOG[5])
        swapped = FULL[:at] + [FULL[at + 1], FULL[at]] + FULL[at + 2:]
        self.assertTrue(boot.check_boot_log(log_of(swapped)).ok)

    def test_stages_out_of_order_do_not_count(self) -> None:
        result = boot.check_boot_log(log_of(ROM + APP_MAIN + MUSE_INIT + BOOTLOADER_LOG))
        self.assertFalse(result.ok)
        self.assertEqual(result.reached, ["rom", "bootloader"][:len(result.reached)])
        self.assertNotIn("app-main", result.reached)

    def test_only_the_first_boot_counts(self) -> None:
        # The first boot stops early; the restart that follows gets further.
        first = ROM + BOOTLOADER_LOG + LOADED + ["abort() was called at PC 0x42001234 on core 0", "Rebooting..."]
        result = boot.check_boot_log(log_of(first + FULL))
        self.assertFalse(result.ok)
        self.assertIn("stopped after `app-loaded`", result.failure)
        # And a clean first boot is not failed by what a later one prints.
        fault = ["Guru Meditation Error: Core  0 panic'ed (LoadProhibited). Exception was unhandled."]
        self.assertTrue(boot.check_boot_log(log_of(FULL + ROM + fault)).ok)
        self.assertEqual(boot.first_boot(log_of(FULL + ROM + fault)), "\n".join(FULL) + "\n")

    def test_an_empty_log_fails(self) -> None:
        result = boot.check_boot_log("")
        self.assertFalse(result.ok)
        self.assertIn("never reached `rom`", result.failure)

    def test_when_a_growing_log_has_decided(self) -> None:
        self.assertFalse(boot.log_decides(log_of(ROM + BOOTLOADER_LOG), "muse-init"))
        self.assertTrue(boot.log_decides(log_of(ROM + BOOTLOADER_LOG + LOADED + APP_START), "app-start"))
        # muse-init waits for the board-init stop, so the saved log shows it.
        self.assertFalse(boot.log_decides(log_of(FULL[:-len(NO_HARDWARE)]), "muse-init"))
        self.assertTrue(boot.log_decides(log_of(FULL), "muse-init"))
        # After the stop, a live run waits for the rest of that boot (its backtrace) up to the restart.
        self.assertFalse(boot.log_decides(log_of(FULL[:-2]), "muse-init"))
        self.assertTrue(boot.log_decides(log_of(HARDWARE_BUILD_IN_QEMU), "muse-init"))    # a stop: no use waiting


class CommandLineTest(unittest.TestCase):
    def run_main(self, *args: str) -> tuple[int, str]:
        out = io.StringIO()
        with redirect_stdout(out), redirect_stderr(out):
            code = boot.main([str(a) for a in args])
        return code, out.getvalue()

    def test_check_log_needs_no_qemu(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            good, bad = Path(tmp) / "good.log", Path(tmp) / "bad.log"
            good.write_text(log_of(FULL))
            bad.write_text(log_of(HARDWARE_BUILD_IN_QEMU))
            code, out = self.run_main("--check-log", good)
            self.assertEqual(code, 0, out)
            self.assertIn("PASS: boot reached `muse-init`", out)
            code, out = self.run_main("--check-log", bad)
            self.assertEqual(code, 1, out)
            self.assertIn("FAIL: the firmware stopped after `app-start`", out)
            code, out = self.run_main("--check-log", bad, "--until", "app-start")
            self.assertEqual(code, 0, out)

    def test_compose_only_writes_the_flash_image(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp) / "build"
            (build / "bootloader").mkdir(parents=True)
            (build / "partition_table").mkdir()
            (build / "bootloader/bootloader.bin").write_bytes(BOOTLOADER)
            (build / "partition_table/partition-table.bin").write_bytes(table_from_csv())
            (build / "muse-gadget.bin").write_bytes(app_image(signed=True))
            flash = Path(tmp) / "flash.bin"
            code, out = self.run_main("--build-dir", build, "--compose-only", "--flash-out", flash)
            self.assertEqual(code, 0, out)
            self.assertIn("muse-gadget 1.0.0+g0badc0de (ESP-IDF v6.0.3), signed", out)
            self.assertEqual(flash.stat().st_size, 16 * 1024 * 1024)
            self.assertEqual(flash.read_bytes()[0x820000], 0xE9)
            if os.name == "posix":      # the app may hold the build's SDK token
                self.assertEqual(flash.stat().st_mode & 0o077, 0)
                # An older output readable by others is replaced by a private file.
                flash.chmod(0o644)
                code, out = self.run_main("--build-dir", build, "--compose-only", "--flash-out", flash)
                self.assertEqual(code, 0, out)
                self.assertEqual(flash.stat().st_mode & 0o777, 0o600)
                self.assertEqual(sorted(p.name for p in Path(tmp).iterdir()), ["build", "flash.bin"])

    def test_inspect_and_write_otadata(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            app, ota = Path(tmp) / "app.bin", Path(tmp) / "otadata_ota1.bin"
            app.write_bytes(app_image(signed=False))
            code, out = self.run_main("--inspect", app)
            self.assertEqual(code, 0, out)
            self.assertIn("project=muse-gadget version=1.0.0+g0badc0de idf=v6.0.3 signed=no ", out)
            ota.write_bytes(b"old")
            ota.chmod(0o644)
            code, out = self.run_main("--write-otadata", ota)
            self.assertEqual(code, 0, out)
            self.assertEqual(ota.read_bytes(), boot.make_otadata(1))
            if os.name == "posix":
                self.assertEqual(ota.stat().st_mode & 0o777, 0o600)
            # Never replaces what isn't a regular file (a device, a directory) ...
            code, out = self.run_main("--write-otadata", tmp)
            self.assertEqual(code, 2, out)
            self.assertIn("not a regular file", out)
            self.assertTrue(Path(tmp).is_dir())
            # ... nor a symbolic link, which would leave its file stale.
            link = Path(tmp) / "latest.bin"
            link.symlink_to(ota)
            code, out = self.run_main("--write-otadata", link)
            self.assertEqual(code, 2, out)
            self.assertIn("symbolic link", out)
            self.assertTrue(link.is_symlink())

    def test_a_bad_log_path_is_refused_before_the_boot(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp) / "build"
            (build / "bootloader").mkdir(parents=True)
            (build / "partition_table").mkdir()
            (build / "bootloader/bootloader.bin").write_bytes(BOOTLOADER)
            (build / "partition_table/partition-table.bin").write_bytes(table_from_csv())
            (build / "muse-gadget.bin").write_bytes(app_image(signed=True))
            code, out = self.run_main("--build-dir", build, "--log", tmp, "--qemu", Path(tmp) / "no-qemu")
            self.assertEqual(code, 2, out)
            self.assertIn("not a regular file", out)
            self.assertNotIn("qemu-system-xtensa", out)     # stopped before looking for QEMU
            # A file where the log's directory would be.
            blocker = Path(tmp) / "file"
            blocker.write_text("x")
            code, out = self.run_main("--build-dir", build, "--log", blocker / "uart.log", "--qemu", Path(tmp) / "no-qemu")
            self.assertEqual(code, 2, out)
            self.assertNotIn("qemu-system-xtensa", out)

    def test_a_missing_build_is_an_environment_error(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            code, out = self.run_main("--build-dir", Path(tmp) / "nothing")
            self.assertEqual(code, 2, out)
            self.assertIn("build the WG1200 first", out)

    def test_the_qemu_command_is_an_esp32s3_with_the_wg1200s_memory(self) -> None:
        cmd = boot.qemu_command("qemu-system-xtensa", Path("/t/flash.bin"), Path("/t/efuse.bin"), Path("/t/u,art.log"))
        self.assertEqual(cmd[:5], ["qemu-system-xtensa", "-M", "esp32s3", "-m", "8M"])
        self.assertIn("file=/t/flash.bin,if=mtd,format=raw", cmd)
        self.assertIn("driver=nvram.esp32s3.efuse,property=drive,value=efuse", cmd)
        self.assertIn("driver=ssi_psram,property=is_octal,value=true", cmd)
        self.assertIn("file,id=uart0,path=/t/u,,art.log", cmd)      # a comma in a path is doubled
        self.assertEqual(cmd[cmd.index("-display") + 1], "none")
        quad = boot.qemu_command("q", Path("f"), Path("e"), Path("u"), octal_psram=False)
        self.assertNotIn("driver=ssi_psram,property=is_octal,value=true", quad)


class ShippedFilesTest(unittest.TestCase):
    def test_the_qemu_overlay_changes_only_what_the_emulator_needs(self) -> None:
        overlay = (ROOT / "devices/sdkconfig.muse-wxm-wg1200-qemu").read_text()
        settings = sorted(line for line in overlay.splitlines() if line.startswith("CONFIG_"))
        self.assertEqual(settings, [
            "CONFIG_ESPTOOLPY_FLASHMODE_DIO=y",
            "CONFIG_ESPTOOLPY_FLASHMODE_QIO=n",
            "CONFIG_SPIRAM_FETCH_INSTRUCTIONS=n",
            "CONFIG_SPIRAM_RODATA=n",
            "CONFIG_SPIRAM_XIP_FROM_PSRAM=n",
        ])

    def test_the_boot_stage_lines_are_the_firmwares(self) -> None:
        # The lines the stages wait for, where the firmware prints them.
        self.assertIn('muse_boot_mark("app_main")', (ROOT / "main/main.c").read_text())
        self.assertIn('ESP_LOGI(TAG, "board: %s", board->name);', (ROOT / "components/muse/muse_app.c").read_text())
        board = (ROOT / "components/muse/boards/board_wxm_wg1200.c").read_text()
        self.assertIn('.name = "WeatherXM WG1200"', board)
        self.assertIn('static const char *TAG = "board_wg1200";', board)
        self.assertIn('TAG, "PCA9535 probe"', board)
        self.assertIn("static esp_err_t init(void)", board)        # init(n): in the probe's error line
        self.assertIn("ESP_ERROR_CHECK(board->init());", (ROOT / "components/muse/muse_app.c").read_text())


if __name__ == "__main__":
    unittest.main()
