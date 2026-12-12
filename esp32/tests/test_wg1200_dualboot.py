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

"""Host test for tools/wg1200_dualboot.sh (backup, signed install, the unit
check before any write) and board.sh's hand-off to it.

Runs the script against a fake esptool package (the library calls
tools/wg1200_unit.py makes), and fake `espsecure.py` and `idf.py` on PATH. The
fake unit's flash holds the partition table in STUB_TABLE at 0xC000, the file
an offset names in STUB_REGIONS there (the rest of the region erased), and
0xA5 bytes elsewhere; flash_md5sum hashes the same contents. Every call is
logged. The fake espsecure.py prints to stdout, as the real one does.
"""

from __future__ import annotations

import binascii
import hashlib
import json
import os
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "tools/wg1200_dualboot.sh"
PORT = "/dev/fake-wg1200"

# A retail WG1200's own partition table (WeatherXM's wg1200-firmware
# partitions_16MB_wxm.csv): (label, type, subtype, offset, size).
STOCK = [
    ("esp_secure_cert", 0x3F, 0x06, 0x00D000, 0x2000),
    ("nvs", 0x01, 0x02, 0x00F000, 0x4000),
    ("otadata", 0x01, 0x00, 0x013000, 0x2000),
    ("phy_init", 0x01, 0x01, 0x015000, 0x1000),
    ("factory", 0x00, 0x00, 0x020000, 0x400000),
    ("ota_0", 0x00, 0x10, 0x420000, 0x400000),
    ("ota_1", 0x00, 0x11, 0x820000, 0x400000),
    ("nvs_key", 0x01, 0x04, 0xC20000, 0x1000),
    ("spiffs", 0x01, 0x82, 0xC21000, 0x300000),
]
DUAL_BOOT = STOCK + [("muse_nvs", 0x01, 0x02, 0xF21000, 0x10000)]
# Another S3 board running Muse (partitions_muse.csv's layout).
OTHER_S3 = [
    ("nvs", 0x01, 0x02, 0x011000, 0x6000),
    ("otadata", 0x01, 0x00, 0x017000, 0x2000),
    ("phy_init", 0x01, 0x01, 0x019000, 0x1000),
    ("ota_0", 0x00, 0x10, 0x020000, 0x600000),
    ("ota_1", 0x00, 0x11, 0x620000, 0x600000),
]


def partition_table(rows, md5=True, flags=None) -> bytes:
    """The table as ESP-IDF's gen_esp32part.py writes it: 32-byte entries,
    then the MD5 entry, padded with 0xFF. FLAGS maps a label to its flags."""
    out = b"".join(struct.pack("<2sBBII16sI", b"\xaa\x50", t, st, off, size, label.encode(),
                               (flags or {}).get(label, 0))
                   for label, t, st, off, size in rows)
    if md5:
        out += b"\xeb\xeb" + b"\xff" * 14 + hashlib.md5(out).digest()
    return out + b"\xff" * (0x1000 - len(out))


BACKUP_REGIONS = [
    (0x000000, 0x16000, "low_flash_0x0_to_0x16000.bin"),
    (0x00C000, 0x01000, "partition-table.bin"),
    (0x00D000, 0x02000, "esp_secure_cert.bin"),
    (0x00F000, 0x04000, "nvs.bin"),
    (0x013000, 0x02000, "otadata.bin"),
    (0x015000, 0x01000, "phy_init.bin"),
    (0xC20000, 0x01000, "nvs_key.bin"),
    (0x820000, 0x400000, "ota_1.bin"),
]


def app_header(project: str, chip_id: int = 9) -> bytes:
    """The first 0x120 bytes of an ESP-IDF app image: image header (chip_id 9:
    ESP32-S3), then its esp_app_desc_t (magic 0xABCD5432) with the project name
    at 0x50."""
    out = bytearray(b"\xff" * 0x120)
    out[0] = 0xE9
    struct.pack_into("<H", out, 12, chip_id)
    struct.pack_into("<I", out, 0x20, 0xABCD5432)
    out[0x50:0x70] = project.encode().ljust(32, b"\0")
    return bytes(out)


def app_image(project: str = "muse-gadget", payload: bytes = b"", chip_id: int = 9) -> bytes:
    """A whole ESP-IDF app image as esptool writes it: header (chip_id, SHA-256
    appended), one segment starting with the esp_app_desc_t, then padding, the
    checksum byte and the SHA-256 of everything before it."""
    desc = bytearray(0x100)
    struct.pack_into("<I", desc, 0, 0xABCD5432)
    desc[0x30:0x50] = project.encode().ljust(32, b"\0")
    data = bytes(desc) + payload
    header = bytearray(struct.pack("<BBBBIBBBBHBHH4sB", 0xE9, 1, 2, 0x4F, 0x42000020, 0xEE, 0, 0, 0,
                                   chip_id, 0, 0, 0xFFFF, bytes(4), 1))
    out = bytes(header) + struct.pack("<II", 0x3C000020, len(data)) + data
    checksum = 0xEF
    for b in data:
        checksum ^= b
    out += bytes(15 - len(out) % 16) + bytes([checksum])
    return out + hashlib.sha256(out).digest()


def sign(image: bytes, key: bytes = b"\x5a", keys: int = 1) -> bytes:
    """image padded to 4 KB, then its Secure Boot V2 signature sector as espsecure.py
    writes it: an RSA block per key (magic 0xE7, version 2, the digest of what precedes
    the sector, key and signature bytes, CRC), then erased bytes."""
    image += b"\xff" * (-len(image) % 0x1000)
    blocks = b""
    for n in range(keys):
        block = bytes([0xE7, 2, 0, 0]) + hashlib.sha256(image).digest() + bytes([key[0] + n]) * 1160
        blocks += block + struct.pack("<I", binascii.crc32(block)) + bytes(16)
    return image + blocks + b"\xff" * (0x1000 - len(blocks))


def muse_image(payload: bytes = b"") -> bytes:
    """A signed Muse Gadget app image for the ESP32-S3, as the WG1200 build writes it."""
    return sign(app_image("muse-gadget", payload))


def otadata(*entries: tuple[int, int]) -> bytes:
    """Two otadata sectors from (seq, state) entries; an absent one is erased."""
    out = b""
    for seq, state in entries:
        crc = binascii.crc32(struct.pack("<I", seq), 0xFFFFFFFF) & 0xFFFFFFFF
        out += struct.pack("<I20sII", seq, b"\xff" * 20, state, crc).ljust(0x1000, b"\xff")
    return out.ljust(0x2000, b"\xff")


# The esptool library calls wg1200_unit.py makes, on a fake unit; each is logged.
FAKE_ESPTOOL = {
    "esptool/__init__.py": "",
    "esptool/loader.py": "class ESPLoader:\n    ESP_ROM_BAUD = 115200\n",
    "esptool/cmds.py": r"""
import hashlib, json, os


def log(*entry):
    with open(os.environ["STUB_LOG"], "a") as f:
        f.write(json.dumps(["esptool", *entry]) + "\n")


def flash(offset, size):
    if offset == 0xC000 and os.environ.get("STUB_TABLE"):
        return open(os.environ["STUB_TABLE"], "rb").read()[:size]
    # A region holds its file from its offset, erased after it, up to 4 MB.
    regions = [(int(at, 0), path) for at, path in json.loads(os.environ.get("STUB_REGIONS", "{}")).items()]
    for at, path in sorted(regions, reverse=True):
        if at <= offset < at + 0x400000:
            data = open(path, "rb").read()[offset - at:offset - at + size]
            return data + b"\xff" * (size - len(data))
    return b"\xa5" * size


def env_offset(name):
    return int(os.environ[name], 0) if os.environ.get(name) else None


class Loader:
    CHIP_NAME = os.environ.get("STUB_CHIP", "ESP32-S3")

    def change_baud(self, baud):
        log("change_baud", baud)

    def read_mac(self, mac_type="BASE_MAC"):
        log("read_mac", mac_type)
        if os.environ.get("STUB_FAIL_READ_MAC"):
            raise RuntimeError("read_mac failed")
        return tuple(int(b, 16) for b in os.environ.get("STUB_MAC", "7c:df:a1:00:00:01").split(":"))

    def flash_md5sum(self, addr, size):
        log("flash_md5sum", addr, size)
        if os.environ.get("STUB_FAIL_MD5"):
            raise RuntimeError("the port went away")
        return hashlib.md5(flash(addr, size)).hexdigest()

    def __exit__(self, *exc):
        log("close")


def detect_chip(port, baud, connect_mode, *args, **kwargs):
    log("connect", port, baud, connect_mode)
    if os.environ.get("STUB_FAIL_CONNECT"):
        raise RuntimeError("no device")
    return Loader()


def run_stub(esp, *args, **kwargs):
    log("run_stub")
    return esp


def attach_flash(esp, *args, **kwargs):
    log("attach_flash")


def read_flash(esp, address, size, output=None, no_progress=False, **kwargs):
    log("read_flash", address, size)
    if address == env_offset("STUB_FAIL_READ_AT"):
        raise RuntimeError("read failed")
    data = flash(address, size)
    if address == env_offset("STUB_SHORT_READ_AT"):
        data = data[:len(data) // 2]   # the port went away mid-read
    return data


def write_flash(esp, addr_data, **kwargs):
    entry = []
    for addr, data in addr_data:
        content = open(data, "rb").read() if isinstance(data, str) else bytes(data)
        entry += [addr, data if isinstance(data, str) else f"<{len(content)} bytes>"]
        with open(os.path.join(os.environ["STUB_WRITTEN"], f"{addr:#08x}.bin"), "wb") as f:
            f.write(content)   # what went to the unit, kept after the run
    log("write_attempts", getattr(esp, "WRITE_FLASH_ATTEMPTS", 2))   # esptool's default: 2
    log("write_flash", *entry)
    if os.environ.get("STUB_FAIL_WRITE"):
        raise RuntimeError("the port went away")
    if os.environ.get("STUB_INTERRUPT_WRITE"):
        raise KeyboardInterrupt   # Ctrl-C mid-write


def reset_chip(esp, reset_mode="hard-reset"):
    log("reset_chip", reset_mode)
""",
}


def install_fake_esptool(stubs: Path) -> Path:
    """The fake esptool package under stubs/py, for PYTHONPATH."""
    for rel, text in FAKE_ESPTOOL.items():
        (stubs / "py" / rel).parent.mkdir(parents=True, exist_ok=True)
        (stubs / "py" / rel).write_text(text)
    return stubs / "py"


FAKE_ESPSECURE = r"""
import json, os, sys

args = sys.argv[1:]
with open(os.environ["STUB_LOG"], "a") as log:
    log.write(json.dumps(["espsecure", *args]) + "\n")
print("espsecure.py v5 fake")
print("STUB-ESPSECURE-STDOUT " + args[0])
if args[0] == os.environ.get("STUB_FAIL_ESPSECURE"):
    sys.exit("espsecure failed")
if args[0] == "sign_data":   # the image through its SHA-256, then a new signature sector
    import binascii, hashlib, struct
    image = open(args[-1], "rb").read()
    at = 24
    for _ in range(image[1]):
        at += 8 + struct.unpack_from("<I", image, at + 4)[0]
    image = image[:at + 15 - at % 16 + 1 + 32]
    image += b"\xff" * (-len(image) % 0x1000)
    block = bytes([0xE7, 2, 0, 0]) + hashlib.sha256(image).digest() + b"\x5b" * 1160
    block += struct.pack("<I", binascii.crc32(block)) + bytes(16)
    with open(args[args.index("--output") + 1], "wb") as f:
        f.write(b"\xa5" * int(os.environ["STUB_SIGNED_BYTES"], 0) if "STUB_SIGNED_BYTES" in os.environ
                else image + block + b"\xff" * (0x1000 - len(block)))
"""


class Wg1200DualbootTest(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)
        self.stubs = self.tmp / "stubs"
        self.stubs.mkdir()
        self.log = self.tmp / "calls.jsonl"
        self.log.write_text("")
        self.backup_dir = self.tmp / "backup"
        self.build_dir = self.tmp / "build"
        (self.build_dir / "partition_table").mkdir(parents=True)
        (self.build_dir / "partition_table/partition-table.bin").write_bytes(partition_table(DUAL_BOOT))
        (self.build_dir / "muse-gadget.bin").write_bytes(muse_image(b"dev-key signed"))
        self.key = self.tmp / "key.pem"
        self.key.write_text("fake key\n")
        self.table = self.tmp / "table.bin"
        self.table.write_bytes(partition_table(STOCK))
        # The unit's flash beyond its table, by offset (see FAKE_ESPTOOL).
        # ota_1 holds Muse unless a test says otherwise, so install needs no
        # backup.
        self.regions: dict[str, str] = {}
        self.flash(0x820000, muse_image())
        self.written = self.tmp / "written"   # what each write_flash wrote, by offset
        self.written.mkdir()
        self.mac = "7c:df:a1:00:00:01"   # the unit's chip

        self.pythonpath = install_fake_esptool(self.stubs)
        (self.stubs / "fake_espsecure.py").write_text(FAKE_ESPSECURE)
        real = sys.executable
        # python3 is this interpreter; it finds the fake esptool first (PYTHONPATH).
        self.stub("python3", f'#!/bin/sh\nexec "{real}" "$@"\n')
        self.stub("espsecure.py", f'#!/bin/sh\nexec "{real}" "{self.stubs}/fake_espsecure.py" "$@"\n')
        self.stub("idf.py", "#!/bin/sh\nexit 0\n")

    def flash(self, offset: int, data: bytes) -> None:
        """What the unit's flash holds from offset (the rest of the region erased)."""
        path = self.tmp / f"flash-{offset:#x}.bin"
        path.write_bytes(data)
        self.regions[hex(offset)] = str(path)

    def stub(self, name: str, body: str) -> None:
        path = self.stubs / name
        path.write_text(body)
        path.chmod(path.stat().st_mode | stat.S_IXUSR)

    def run_script(self, *args: str, script: Path = SCRIPT, **env: str) -> subprocess.CompletedProcess[str]:
        full_env = {
            **os.environ,
            "PATH": f"{self.stubs}{os.pathsep}{os.environ['PATH']}",
            "STUB_LOG": str(self.log),
            "PYTHONPATH": str(self.pythonpath),
            "BUILD_DIR": str(self.build_dir),
            "BACKUP_DIR": str(self.backup_dir),
            "STUB_TABLE": str(self.table),
            "STUB_REGIONS": json.dumps(self.regions),
            "STUB_WRITTEN": str(self.written),
            "STUB_MAC": self.mac,
            **env,
        }
        full_env.pop("PORT", None)
        if "BAUD" not in env:
            full_env.pop("BAUD", None)
        if "WXM_SIGNING_KEY" not in env:
            full_env.pop("WXM_SIGNING_KEY", None)
        return subprocess.run(
            ["/bin/bash", str(script), *args], env=full_env, capture_output=True, text=True,
        )

    def calls(self, tool: str) -> list[list]:
        lines = [json.loads(line) for line in self.log.read_text().splitlines()]
        return [line[1:] for line in lines if line[0] == tool]

    def read_regions(self) -> list[list[int]]:
        """[offset, size] of each read from the unit, in order."""
        return [c[1:] for c in self.calls("esptool") if c[0] == "read_flash"]

    def writes(self) -> list[list[str]]:
        return [c[1:] for c in self.calls("esptool") if c[0] == "write_flash"]

    def connects(self) -> list[list]:
        return [c[1:] for c in self.calls("esptool") if c[0] == "connect"]

    def test_backup_reads_each_region_whole_over_one_connection(self) -> None:
        result = self.run_script("backup", PORT)
        self.assertEqual(result.returncode, 0, result.stderr)
        [saved] = self.backup_dir.iterdir()
        check, *regions = self.read_regions()
        self.assertEqual(check, [0xC000, 0x1000])   # the unit's table, before anything is saved
        self.assertEqual(regions, [[offset, size] for offset, size, _ in BACKUP_REGIONS])
        # One connection at the ROM loader's baud, esptool's stub (as its command line
        # runs it), then 460800, and a restart at the end.
        self.assertEqual(self.connects(), [[PORT, 115200, "default-reset"]])
        ops = [c[0] for c in self.calls("esptool")]
        self.assertEqual(ops[:4], ["connect", "run_stub", "change_baud", "attach_flash"])
        self.assertIn(["change_baud", 460800], self.calls("esptool"))
        self.assertEqual(self.calls("esptool")[-2:], [["reset_chip", "hard-reset"], ["close"]])
        self.assertEqual(
            {p.name: p.stat().st_size for p in saved.iterdir() if p.name not in ("SHA256SUMS", "mac.txt")},
            {name: size for _, size, name in BACKUP_REGIONS},
        )
        self.assertEqual((saved / "mac.txt").read_text(), "7c:df:a1:00:00:01\n")
        self.assertEqual(
            sorted((saved / "SHA256SUMS").read_text().splitlines()),
            sorted(f"{hashlib.sha256((saved / name).read_bytes()).hexdigest()}  {name}"
                   for name in [n for _, _, n in BACKUP_REGIONS] + ["mac.txt"]),
        )

    def test_backup_stops_at_the_first_failed_read(self) -> None:
        result = self.run_script("backup", PORT, STUB_FAIL_READ_AT="0x00F000")
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual([r[0] for r in self.read_regions()[1:]], [0x000000, 0x00C000, 0x00D000, 0x00F000])
        self.assertNotIn("Backup saved", result.stdout)
        [left] = self.backup_dir.iterdir()
        self.assertTrue(left.name.endswith(".partial"), left.name)

    def test_a_backup_never_replaces_an_earlier_one(self) -> None:
        earlier = self.backup_dir / "20260101T000000Z"
        earlier.mkdir(parents=True)
        (earlier / "esp_secure_cert.bin").write_bytes(b"another unit")
        result = self.run_script("backup", PORT)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((earlier / "esp_secure_cert.bin").read_bytes(), b"another unit")
        self.assertEqual(len(list(self.backup_dir.iterdir())), 2)

    def test_another_board_is_never_backed_up(self) -> None:
        self.table.write_bytes(partition_table(OTHER_S3))
        result = self.run_script("backup", PORT)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(len(self.read_regions()), 1)
        self.assertFalse(self.backup_dir.exists())

    def written_at(self, offset: int) -> bytes:
        return (self.written / f"{offset:#08x}.bin").read_bytes()

    def test_signed_install_writes_only_the_signed_image(self) -> None:
        # The build's unsigned image is the one signed with the key, not its signed muse-gadget.bin.
        (self.build_dir / "muse-gadget-unsigned.bin").write_bytes(app_image("muse-gadget", b"unsigned"))
        result = self.run_script("install", PORT, WXM_SIGNING_KEY=str(self.key))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual([c[0] for c in self.calls("espsecure")], ["sign_data", "verify_signature"])
        [write] = self.writes()
        # The table, the image, then the selector: the unit boots ota_1 only once it is written.
        self.assertEqual(write[::2], [0x00C000, 0x820000, 0x013000])
        self.assertEqual(self.written_at(0xC000), partition_table(DUAL_BOOT))
        self.assertEqual(self.written_at(0x820000), sign(app_image("muse-gadget", b"unsigned"), b"\x5b"))
        self.assertEqual(self.written_at(0x13000), otadata((1, 2), (2, 2)))   # ota_1
        # Signed into this install's own directory, not the build directory others share.
        [signing] = [c for c in self.calls("espsecure") if c[0] == "sign_data"]
        signed = Path(signing[signing.index("--output") + 1])
        self.assertFalse(signed.is_relative_to(self.build_dir), signed)
        self.assertFalse(signed.exists(), "removed after the install")
        self.assertNotIn("STUB-ESPSECURE-STDOUT", result.stdout)
        self.assertIn("STUB-ESPSECURE-STDOUT sign_data", result.stderr)
        self.assertIn("STUB-ESPSECURE-STDOUT verify_signature", result.stderr)

    def test_unsigned_install_writes_the_build_image(self) -> None:
        result = self.run_script("install", PORT)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.calls("espsecure"), [])
        self.assertEqual(len(self.writes()), 1)
        self.assertEqual(self.written_at(0x820000), muse_image(b"dev-key signed"))

    def test_install_writes_nothing_when_signing_or_verification_fails(self) -> None:
        for step in ("sign_data", "verify_signature"):
            with self.subTest(step=step):
                self.log.write_text("")
                result = self.run_script("install", PORT, WXM_SIGNING_KEY=str(self.key), STUB_FAIL_ESPSECURE=step)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(self.calls("esptool"), [])

    def test_an_image_bigger_than_ota_1_is_never_written(self) -> None:
        image = self.build_dir / "muse-gadget.bin"
        for size, fits in ((0x400000, True), (0x400001, False)):
            with self.subTest(size=hex(size)):
                self.log.write_text("")
                image.write_bytes(muse_image().ljust(size, b"\xa5"))
                result = self.run_script("install", PORT)
                if fits:
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(self.written_at(0x820000), image.read_bytes())
                else:
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn("ota_1", result.stderr)
                    self.assertEqual(self.calls("esptool"), [])   # not even the unit's table is read

    def test_the_signed_image_is_the_one_checked(self) -> None:
        result = self.run_script("install", PORT, WXM_SIGNING_KEY=str(self.key), STUB_SIGNED_BYTES="0x400001")
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual([c[0] for c in self.calls("espsecure")], ["sign_data", "verify_signature"])
        self.assertIn("muse-gadget-signed.bin", result.stderr)
        self.assertEqual(self.calls("esptool"), [])

    def test_a_table_bigger_than_its_sector_is_never_written(self) -> None:
        # The entries match, so only the file's length gives it away.
        (self.build_dir / "partition_table/partition-table.bin").write_bytes(partition_table(DUAL_BOOT) + b"\xa5")
        result = self.run_script("install", PORT)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("partition table", result.stderr)
        self.assertEqual(self.calls("esptool"), [])

    def test_nothing_is_written_to_a_board_without_a_wg1200_table(self) -> None:
        stock = partition_table(STOCK)
        tables = {
            "another S3": partition_table(OTHER_S3),
            "blank flash": b"\xff" * 0x1000,
            "not a table": b"\xa5" * 0x1000,
            "bad checksum": stock[:0x135] + b"\x00" + stock[0x136:],
            "read-only nvs": partition_table(STOCK, flags={"nvs": 2}),
        }
        for name, table in tables.items():
            for command in ("install", "boot-muse", "boot-weatherxm"):
                with self.subTest(board=name, command=command):
                    self.log.write_text("")
                    self.table.write_bytes(table)
                    result = self.run_script(command, PORT)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertEqual(self.writes(), [])
                    self.assertIn("nothing written", result.stderr)

    def test_a_stock_or_dual_boot_wg1200_is_written(self) -> None:
        tables = {   # name: (the unit's table, whether Muse is installed)
            "stock": (partition_table(STOCK), False),
            "no checksum": (partition_table(STOCK, md5=False), False),
            "dual-boot": (partition_table(DUAL_BOOT), True),
            "another order": (partition_table(list(reversed(DUAL_BOOT))), True),
        }
        for name, (table, installed) in tables.items():
            for command in ("install", "boot-weatherxm", "boot-muse")[:3 if installed else 2]:
                with self.subTest(table=name, command=command):
                    self.table.write_bytes(table)
                    if not installed:   # stock firmware in ota_1: install needs a backup of it
                        self.flash(0x820000, app_header("wg1200-firmware"))
                        shutil.rmtree(self.backup_dir, ignore_errors=True)
                        self.assertEqual(self.run_script("backup", PORT).returncode, 0)
                    else:
                        self.flash(0x820000, muse_image())
                    self.log.write_text("")
                    result = self.run_script(command, PORT)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(len(self.writes()), 1)
                    self.assertEqual(self.read_regions()[0], [0xC000, 0x1000])

    def test_boot_muse_needs_muse_installed(self) -> None:
        result = self.run_script("boot-muse", PORT)   # a stock unit
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.writes(), [])
        self.assertIn("Muse isn't installed", result.stderr)

    def test_install_writes_only_the_dual_boot_table(self) -> None:
        for name, rows in (("another S3's", OTHER_S3), ("the stock", STOCK)):
            with self.subTest(build_table=name):
                self.log.write_text("")
                (self.build_dir / "partition_table/partition-table.bin").write_bytes(partition_table(rows))
                result = self.run_script("install", PORT)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(self.calls("esptool"), [])
                self.assertIn("isn't the WG1200 dual-boot table", result.stderr)

    def stock_unit_running_ota_1(self) -> None:
        """A stock WG1200 that last updated into ota_1 and runs WeatherXM from it."""
        self.table.write_bytes(partition_table(STOCK))
        self.flash(0x013000, otadata((2, 2), (1, 2)))   # seq 2: ota_1
        self.flash(0x420000, app_header("wg1200-firmware"))
        self.flash(0x820000, app_header("wg1200-firmware"))

    def test_install_over_stock_firmware_needs_a_backup(self) -> None:
        self.stock_unit_running_ota_1()
        result = self.run_script("install", PORT)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.writes(), [])
        self.assertIn("runs wg1200-firmware from ota_1", result.stdout)
        self.assertIn("Run '", result.stderr)
        self.assertIn("backup' first; nothing written", result.stderr)
        # The selector and ota_1's header, each read whole, and the chip's MAC.
        self.assertEqual(self.read_regions(), [[0xC000, 0x1000], [0x13000, 0x2000], [0x820000, 0x120]])
        self.assertEqual(len([c for c in self.calls("esptool") if c[0] == "read_mac"]), 1)

    def test_install_over_stock_firmware_with_a_backup_of_it(self) -> None:
        self.stock_unit_running_ota_1()
        self.assertEqual(self.run_script("backup", PORT).returncode, 0)
        [saved] = self.backup_dir.iterdir()
        self.assertEqual((saved / "ota_1.bin").read_bytes()[:0x120], app_header("wg1200-firmware"))
        self.log.write_text("")
        result = self.run_script("install", PORT)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(f"checked against the unit: {saved}", result.stdout)
        self.assertEqual([c[1:] for c in self.calls("esptool") if c[0] == "flash_md5sum"], [[0x820000, 0x400000]])
        self.assertEqual(len(self.writes()), 1)
        self.assertEqual(len(self.connects()), 1)   # checked and written over one connection

    def test_a_backup_that_isnt_the_unit_now_is_not_used(self) -> None:
        def no_ota_1(saved: Path) -> None:   # a backup from before backups held ota_1
            (saved / "ota_1.bin").unlink()
            sums = (saved / "SHA256SUMS").read_text().splitlines()
            (saved / "SHA256SUMS").write_text("".join(f"{line}\n" for line in sums if "ota_1" not in line))

        def changed(name: str):
            return lambda saved: (saved / name).write_bytes(b"\0" + (saved / name).read_bytes()[1:])

        cases = {
            "the unit updated since": lambda saved: self.flash(0x013000, otadata((2, 2), (3, 2))),
            # The same release on another chip: same table, otadata, ota_1 and (erased) certificate.
            "another chip's": lambda saved: setattr(self, "mac", "7c:df:a1:00:00:02"),
            "the unit's ota_1 changed since": lambda saved: self.flash(0x820000, app_header("wg1200-fw-v2")),
            "a file changed after the backup": changed("ota_1.bin"),
            "its otadata is another unit's": lambda saved: [changed("otadata.bin")(saved), self.rehash(saved)],
            "no ota_1 in it": no_ota_1,
            "no SHA256SUMS": lambda saved: (saved / "SHA256SUMS").unlink(),
            "left partial": lambda saved: saved.rename(saved.with_name(saved.name + ".partial")),
        }
        for name, spoil in cases.items():
            with self.subTest(name):
                shutil.rmtree(self.backup_dir, ignore_errors=True)
                self.mac = "7c:df:a1:00:00:01"
                self.stock_unit_running_ota_1()
                self.assertEqual(self.run_script("backup", PORT).returncode, 0)
                [saved] = self.backup_dir.iterdir()
                spoil(saved)
                self.log.write_text("")
                result = self.run_script("install", PORT)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(self.writes(), [])
                self.assertIn("nothing written", result.stderr)

    def rehash(self, saved: Path) -> None:
        """Rewrites a backup's SHA256SUMS for its files as they are."""
        (saved / "SHA256SUMS").write_text("".join(
            f"{hashlib.sha256(p.read_bytes()).hexdigest()}  {p.name}\n"
            for p in sorted(saved.iterdir()) if p.name != "SHA256SUMS"))

    def test_reinstalling_over_muse_needs_no_backup(self) -> None:
        self.table.write_bytes(partition_table(DUAL_BOOT))
        self.flash(0x013000, otadata((1, 2), (2, 2)))   # seq 2: ota_1, Muse
        result = self.run_script("install", PORT)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(any(c[0] in ("flash_md5sum", "read_mac") for c in self.calls("esptool")))
        self.assertEqual(len(self.writes()), 1)

    def test_install_needs_whole_reads_of_the_selector_ota_1_and_mac(self) -> None:
        self.stock_unit_running_ota_1()
        self.assertEqual(self.run_script("backup", PORT).returncode, 0)
        failures = [{how: offset} for offset in ("0x013000", "0x820000")
                    for how in ("STUB_FAIL_READ_AT", "STUB_SHORT_READ_AT")]
        failures += [{"STUB_FAIL_READ_MAC": "1"}, {"STUB_MAC": "unknown"}]
        for env in failures:
            with self.subTest(**env):
                self.log.write_text("")
                result = self.run_script("install", PORT, **env)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(self.writes(), [])
                self.assertIn("could not read", result.stderr)

    def test_boot_weatherxm_reads_this_units_ota_0_header_whole(self) -> None:
        self.table.write_bytes(partition_table(DUAL_BOOT))
        self.flash(0x420000, app_header("wg1200-firmware"))
        # Another unit's header, left by an earlier run, is never used.
        (self.build_dir / "ota0_hdr.bin").write_bytes(app_header("wg1200-firmware"))
        for how in ("STUB_FAIL_READ_AT", "STUB_SHORT_READ_AT"):
            with self.subTest(how=how):
                self.log.write_text("")
                result = self.run_script("boot-weatherxm", PORT, **{how: "0x420000"})
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(self.writes(), [])
                self.assertIn("could not read ota_0's image header", result.stderr)

    def test_boot_weatherxm_picks_ota_0_only_for_weatherxm_firmware_there(self) -> None:
        self.table.write_bytes(partition_table(DUAL_BOOT))
        for header, slot in ((app_header("wg1200-firmware"), "ota_0"), (app_header("muse-gadget"), "factory"),
                             (b"\xff" * 0x120, "factory")):
            with self.subTest(slot=slot, header=header[0x50:0x60]):
                self.log.write_text("")
                self.flash(0x420000, header)
                result = self.run_script("boot-weatherxm", PORT)
                self.assertEqual(result.returncode, 0, result.stderr)
                [write] = self.writes()
                self.assertEqual(write[0::2], [0x013000])
                want = b"\xff" * 0x2000 if slot == "factory" else otadata((3, 2), (2, 2))
                self.assertEqual((self.written / "0x013000.bin").read_bytes(), want)
                self.assertIn(f"switched to WeatherXM ({slot})", result.stdout)
                # Made for this run alone, in memory: no file in the build directory another run shares.
                self.assertEqual(write[1], "<8192 bytes>")

    def test_each_command_checks_and_writes_the_unit_over_one_connection(self) -> None:
        self.table.write_bytes(partition_table(DUAL_BOOT))
        self.flash(0x420000, app_header("wg1200-firmware"))
        for command in ("install", "boot-weatherxm", "boot-muse"):
            with self.subTest(command=command):
                self.log.write_text("")
                result = self.run_script(command, PORT)
                self.assertEqual(result.returncode, 0, result.stderr)
                ops = [c[0] for c in self.calls("esptool")]
                self.assertEqual(ops.count("connect"), 1, ops)
                self.assertLess(ops.index("read_flash"), ops.index("write_flash"))
                self.assertEqual(ops[-3:], ["write_flash", "reset_chip", "close"])

    def test_a_unit_that_goes_away_after_its_checks_gets_nothing_written(self) -> None:
        # With its backup checked by table, otadata and MAC, the unit drops off before
        # its ota_1 is verified: nothing is written, and no other device is opened.
        self.stock_unit_running_ota_1()
        self.assertEqual(self.run_script("backup", PORT).returncode, 0)
        self.log.write_text("")
        result = self.run_script("install", PORT, STUB_FAIL_MD5="1")
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.writes(), [])
        self.assertEqual(len(self.connects()), 1)
        self.assertIn("nothing written", result.stderr)

    def test_a_write_that_fails_says_the_unit_may_be_partly_written(self) -> None:
        self.table.write_bytes(partition_table(DUAL_BOOT))
        for command in ("install", "boot-weatherxm", "boot-muse"):
            with self.subTest(command=command):
                self.log.write_text("")
                result = self.run_script(command, PORT, STUB_FAIL_WRITE="1")
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("failed partway", result.stderr)
                self.assertNotIn("nothing written", result.stderr)
                # Left in download mode, as esptool leaves it: a restart would boot the half-written flash.
                ops = [c[0] for c in self.calls("esptool")]
                self.assertNotIn("reset_chip", ops)
                self.assertEqual(ops[-2:], ["write_flash", "close"])

    def test_ctrl_c_during_a_write_leaves_the_unit_in_download_mode(self) -> None:
        self.table.write_bytes(partition_table(DUAL_BOOT))
        for command in ("install", "boot-weatherxm", "boot-muse"):
            with self.subTest(command=command):
                self.log.write_text("")
                result = self.run_script(command, PORT, STUB_INTERRUPT_WRITE="1")
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("may be partly written", result.stderr)
                ops = [c[0] for c in self.calls("esptool")]
                self.assertNotIn("reset_chip", ops)
                self.assertEqual(ops[-2:], ["write_flash", "close"])

    def test_a_refused_install_leaves_the_unit_running(self) -> None:
        self.stock_unit_running_ota_1()
        result = self.run_script("install", PORT)   # no backup
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.calls("esptool")[-2:], [["reset_chip", "hard-reset"], ["close"]])

    def test_only_an_esp32_s3_is_touched(self) -> None:
        for command in ("backup", "install", "boot-weatherxm", "boot-muse"):
            with self.subTest(command=command):
                self.log.write_text("")
                result = self.run_script(command, PORT, STUB_CHIP="ESP32-C3")
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(self.read_regions(), [])
                self.assertEqual(self.writes(), [])
                self.assertIn("not the WG1200's ESP32-S3", result.stderr)

    def run_unit(self, *args: str, **env: str) -> subprocess.CompletedProcess[str]:
        """tools/wg1200_unit.py on its own, as another script might call it."""
        full_env = {**os.environ, "PYTHONPATH": str(self.pythonpath), "STUB_LOG": str(self.log),
                    "STUB_TABLE": str(self.table), "STUB_REGIONS": json.dumps(self.regions),
                    "STUB_WRITTEN": str(self.written), "STUB_MAC": self.mac, **env}
        return subprocess.run([sys.executable, str(ROOT / "tools/wg1200_unit.py"), *args],
                              env=full_env, capture_output=True, text=True)

    def test_the_unit_tool_checks_the_bytes_it_writes(self) -> None:
        # Whatever ran before it (a rebuild replacing a file after the script's checks),
        # it writes only a dual-boot table that fits its sector and an image that fits ota_1.
        table, image = self.build_dir / "partition_table/partition-table.bin", self.build_dir / "muse-gadget.bin"
        cases = {
            "an image past ota_1": (partition_table(DUAL_BOOT), muse_image().ljust(0x400001, b"\xa5")),
            "an empty image": (partition_table(DUAL_BOOT), b""),
            "a 1-byte image": (partition_table(DUAL_BOOT), b"\xe9"),
            "a header cut short": (partition_table(DUAL_BOOT), muse_image()[:0x100]),
            "not an app image": (partition_table(DUAL_BOOT), b"\xa5" * 0x1000),
            "another project's image": (partition_table(DUAL_BOOT), app_header("wg1200-firmware") + bytes(64)),
            "an image for another chip": (partition_table(DUAL_BOOT), app_image("muse-gadget", chip_id=0x17)),
            "only an image's header": (partition_table(DUAL_BOOT), app_header("muse-gadget")),
            "an image cut short": (partition_table(DUAL_BOOT), app_image("muse-gadget", bytes(0x1000))[:-0x800]),
            "an image with a changed byte": (partition_table(DUAL_BOOT), muse_image(bytes(0x1000)).replace(
                bytes(0x40), b"\1" + bytes(0x3F), 1)),
            "an image whose SHA-256 doesn't match": (partition_table(DUAL_BOOT), sign(app_image("muse-gadget")[:-1] + b"\0")),
            "an image without its signature block": (partition_table(DUAL_BOOT), app_image("muse-gadget")),
            "an image whose signature block is cut": (partition_table(DUAL_BOOT), muse_image()[:-0x1000 + 600]),
            # A file cut right after its first key's block: a unit may trust only the second key.
            "a two-key image cut between its blocks": (partition_table(DUAL_BOOT),
                                                       sign(app_image("muse-gadget"), keys=2)[:-0x1000 + 1216]),
            "another image's signature block": (partition_table(DUAL_BOOT),
                                                app_image("muse-gadget", b"v2").ljust(0x1000, b"\xff")
                                                + muse_image()[-0x1000:]),
            "the stock table": (partition_table(STOCK), muse_image()),
            "a table past its sector": (partition_table(DUAL_BOOT) + b"\xa5", muse_image()),
        }
        for name, (table_bytes, image_bytes) in cases.items():
            with self.subTest(name):
                self.log.write_text("")
                table.write_bytes(table_bytes)
                image.write_bytes(image_bytes)
                result = self.run_unit("install", PORT, "460800", str(table), str(image), str(self.backup_dir))
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("nothing written", result.stderr)
                self.assertEqual(self.calls("esptool"), [])   # refused before connecting

    def test_the_unit_tool_keeps_backups_out_of_the_checkout(self) -> None:
        where = ROOT / f"refused-{os.getpid()}-{self.tmp.name}"
        result = self.run_unit("backup", PORT, "460800", str(where))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("inside the checkout", result.stderr)
        self.assertEqual(self.calls("esptool"), [])
        self.assertFalse(where.exists())

    def test_an_install_that_stopped_partway_can_be_run_again_with_the_same_backup(self) -> None:
        self.stock_unit_running_ota_1()
        self.assertEqual(self.run_script("backup", PORT).returncode, 0)
        [saved] = self.backup_dir.iterdir()
        # The connection dropped after the table (and, separately, after the selector too):
        # ota_1 still holds the stock image the backup has.
        for state, selector in (("only the table written", otadata((2, 2), (1, 2))),     # the unit's own
                                ("table and selector written", otadata((1, 2), (2, 2)))):  # install's
            with self.subTest(state):
                self.log.write_text("")
                self.table.write_bytes(partition_table(DUAL_BOOT))
                self.flash(0x013000, selector)
                result = self.run_script("install", PORT)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn(f"checked against the unit: {saved}", result.stdout)
                self.assertEqual(len(self.writes()), 1)

    def test_a_lost_connection_fails_the_write_instead_of_reconnecting(self) -> None:
        # esptool would reopen the port and write to whatever answers there, unchecked.
        self.table.write_bytes(partition_table(DUAL_BOOT))
        for command in ("install", "boot-weatherxm", "boot-muse"):
            with self.subTest(command=command):
                self.log.write_text("")
                self.assertEqual(self.run_script(command, PORT).returncode, 0)
                self.assertEqual([c[1:] for c in self.calls("esptool") if c[0] == "write_attempts"], [[1]])

    def test_an_install_that_stopped_after_the_build_table_can_run_again(self) -> None:
        # ESP-IDF writes a 0xC00-byte partition-table.bin; the unit reads back its 4 KB sector.
        self.stock_unit_running_ota_1()
        self.assertEqual(self.run_script("backup", PORT).returncode, 0)
        built = partition_table(DUAL_BOOT)[:0xC00]
        (self.build_dir / "partition_table/partition-table.bin").write_bytes(built)
        self.table.write_bytes(built.ljust(0x1000, b"\xff"))
        self.log.write_text("")
        result = self.run_script("install", PORT)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(len(self.writes()), 1)

    def test_only_another_app_image_in_ota_1_needs_a_backup(self) -> None:
        # An install or update that stopped partway left no image there that boots: a
        # retry rewrites it, as main did. A valid WeatherXM image still needs its backup.
        self.table.write_bytes(partition_table(DUAL_BOOT))
        self.flash(0x013000, otadata((2, 2), (1, 2)))
        torn = bytearray(app_header("wg1200-firmware"))
        torn[0x20:0x24] = b"\x00\x00\xff\xff"   # its first page half programmed
        for name, slot, ok in (("erased", b"", True),
                               ("first sector erased, data after it", b"\xff" * 0x1000 + b"stock bytes", True),
                               ("a torn first sector", bytes(torn) + b"stock bytes", True),
                               ("WeatherXM", app_header("wg1200-firmware") + b"stock bytes", False)):
            with self.subTest(name):
                self.log.write_text("")
                self.flash(0x820000, slot)
                result = self.run_script("install", PORT)   # no backup
                self.assertEqual(result.returncode == 0, ok, result.stderr)
                self.assertEqual(len(self.writes()), 1 if ok else 0)

    def test_a_baud_below_the_rom_loaders_is_used_from_the_start(self) -> None:
        for baud, connect, change in (("57600", 57600, None), ("460800", 115200, 460800)):
            with self.subTest(baud=baud):
                self.log.write_text("")
                self.assertEqual(self.run_script("boot-weatherxm", PORT, BAUD=baud).returncode, 0)
                self.assertEqual(self.connects(), [[PORT, connect, "default-reset"]])
                self.assertEqual([c[1:] for c in self.calls("esptool") if c[0] == "change_baud"],
                                 [[change]] if change else [])

    def test_boot_muse_needs_muse_in_ota_1(self) -> None:
        # A table-only install left WeatherXM in ota_1: selecting it wouldn't boot Muse.
        self.table.write_bytes(partition_table(DUAL_BOOT))
        whole = muse_image(b"muse" * 0x4000)
        two_keys = sign(app_image("muse-gadget", b"muse" * 0x4000), keys=2)
        cases = {
            "WeatherXM": (app_header("wg1200-firmware"), False),
            "erased": (b"", False),
            "only Muse's header": (app_header("muse-gadget"), False),   # an install that stopped after it
            "Muse cut short": (whole[:len(whole) // 2], False),
            "Muse with a changed byte": (whole[:0x200] + b"\0" + whole[0x201:], False),
            # A write cut in its last sector: the signature block startup needs is part erased.
            "Muse, its signature block cut": (whole[:-0x1000 + 600] + b"\xff" * (0x1000 - 600), False),
            # Signed with two keys (a key rotation): the unit may trust only the second.
            "Muse, its second signature block cut": (two_keys[:-0x1000 + 1216 + 600] + b"\xff" * (0x1000 - 1816),
                                                     False),
            # Cut right after the first block's CRC: its padding and the second block are erased.
            "Muse, cut after its first block's CRC": (two_keys[:-0x1000 + 1200] + b"\xff" * (0x1000 - 1200), False),
            "Muse signed with two keys": (two_keys, True),
            "Muse without a signature block": (app_image("muse-gadget", b"muse" * 0x4000), False),
            "Muse, whole": (whole, True),
        }
        for name, (slot, ok) in cases.items():
            with self.subTest(name):
                self.log.write_text("")
                self.flash(0x820000, slot)
                result = self.run_script("boot-muse", PORT)
                self.assertEqual(result.returncode == 0, ok, result.stderr)
                self.assertEqual(len(self.writes()), 1 if ok else 0)

    def test_an_install_that_stopped_while_writing_ota_1_runs_again(self) -> None:
        # The new image is shorter than what ota_1 held: a drop after the erase leaves an
        # erased first sector and the old image's tail. A retry rewrites it, as main did.
        for name, old in (("over stock firmware", app_header("wg1200-firmware")),
                          ("reinstalling over Muse", muse_image())):
            with self.subTest(name):
                shutil.rmtree(self.backup_dir, ignore_errors=True)
                self.table.write_bytes(partition_table(DUAL_BOOT))
                self.flash(0x013000, otadata((2, 2), (1, 2)))
                self.flash(0x820000, b"\xff" * 0x1000 + (old + b"\xa5" * 0x200000)[0x1000:])
                self.log.write_text("")
                result = self.run_script("install", PORT)   # no backup
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("no valid image header", result.stdout)
                self.assertEqual(len(self.writes()), 1)

    def test_a_torn_partition_table_is_a_layout_error(self) -> None:
        # A drop while the table's sector was rewritten: no recovery guesses at the layout.
        self.table.write_bytes(partition_table(DUAL_BOOT)[:0x40] + b"\xff" * 0xFC0)
        result = self.run_script("install", PORT)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("no WG1200 partition table", result.stderr)
        self.assertEqual(self.writes(), [])

    def test_a_stock_selector_only_matches_its_own_backup(self) -> None:
        # Untouched stock table: install never wrote the selector, so the backup's must be the unit's.
        self.stock_unit_running_ota_1()
        self.flash(0x013000, b"")   # boots factory
        self.assertEqual(self.run_script("backup", PORT).returncode, 0)
        self.flash(0x013000, otadata((1, 2), (2, 2)))   # now boots ota_1, as install's selector would
        self.log.write_text("")
        result = self.run_script("install", PORT)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("otadata.bin isn't the unit's now", result.stderr)
        self.assertEqual(self.writes(), [])

    def test_backups_default_to_a_private_directory_outside_the_checkout(self) -> None:
        home = self.tmp / "home"
        home.mkdir()
        env = {k: v for k, v in os.environ.items() if k not in ("XDG_DATA_HOME", "BACKUP_DIR", "PORT")}
        env.update(PATH=f"{self.stubs}{os.pathsep}{os.environ['PATH']}", STUB_LOG=str(self.log),
                   STUB_TABLE=str(self.table), HOME=str(home), BUILD_DIR=str(self.build_dir),
                   PYTHONPATH=str(self.pythonpath), STUB_WRITTEN=str(self.written))
        result = subprocess.run(["/bin/bash", str(SCRIPT), "backup", PORT], env=env, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        backups = home / ".local/share/muse-gadgets/wg1200-backups"
        [saved] = backups.iterdir()
        self.assertEqual({p.name for p in saved.iterdir()},
                         {name for _, _, name in BACKUP_REGIONS} | {"SHA256SUMS", "mac.txt"})
        for d in (backups, saved):
            self.assertEqual(stat.S_IMODE(d.stat().st_mode), 0o700, d)
        for p in saved.iterdir():
            self.assertEqual(stat.S_IMODE(p.stat().st_mode), 0o600, p.name)

    def test_a_backup_directory_in_the_checkout_is_refused(self) -> None:
        link = self.tmp / "link-into-checkout"
        link.symlink_to(ROOT.parent)
        unique = f"refused-{os.getpid()}-{self.tmp.name}"
        for where in (ROOT.parent / "backups" / unique, ROOT / unique, link / unique):
            with self.subTest(where=str(where)):
                self.log.write_text("")
                result = self.run_script("backup", PORT, BACKUP_DIR=str(where))
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("inside the checkout", result.stderr)
                self.assertEqual(self.calls("esptool"), [])
                self.assertFalse(where.exists())
        # Run through a link to the checkout's esp32/: still the same checkout.
        (self.tmp / "esp32-link").symlink_to(ROOT)
        where = ROOT.parent / "backups" / unique
        result = self.run_script("backup", PORT, script=self.tmp / "esp32-link/tools/wg1200_dualboot.sh",
                                 BACKUP_DIR=str(where))
        self.assertIn("inside the checkout", result.stderr)
        self.assertFalse(where.exists())

    def test_a_build_directory_git_tracks_is_refused(self) -> None:
        inside = subprocess.run(["git", "-C", str(ROOT), "rev-parse", "--is-inside-work-tree"],
                                capture_output=True, text=True)
        if inside.stdout.strip() != "true":
            self.skipTest("not a git checkout")
        for command in ("install", "boot-muse", "boot-weatherxm", "build"):
            with self.subTest(command=command):
                self.log.write_text("")
                result = self.run_script(command, PORT, BUILD_DIR=str(ROOT / "tools"))
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("git tracks", result.stderr)
                self.assertEqual(self.calls("esptool"), [])


class BoardShHandoffTest(unittest.TestCase):
    """board.sh flash wg1200 writes the image of the options it was given."""

    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)
        self.root = self.tmp / "esp32"
        for rel in ("tools/muse/board.sh", "tools/muse/ports.py", "tools/wg1200_dualboot.sh",
                    "tools/wg1200_unit.py", "partitions_wg1200_dualboot.csv"):
            (self.root / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(ROOT / rel, self.root / rel)
        for build in ("build-muse-wxm-wg1200", "build-muse-wxm-wg1200-bench"):
            (self.root / build / "partition_table").mkdir(parents=True)
            (self.root / build / "partition_table/partition-table.bin").write_bytes(partition_table(DUAL_BOOT))
            (self.root / build / "muse-gadget.bin").write_bytes(muse_image(build.encode()))
        stubs = self.tmp / "stubs"
        stubs.mkdir()
        pythonpath = install_fake_esptool(stubs)
        (stubs / "python3").write_text(f'#!/bin/sh\nexec "{sys.executable}" "$@"\n')
        written = self.tmp / "written"
        written.mkdir()
        (stubs / "idf.py").write_text("#!/bin/sh\nexit 0\n")
        for name in ("python3", "idf.py"):
            (stubs / name).chmod(0o755)
        self.table = self.tmp / "table.bin"
        self.table.write_bytes(partition_table(STOCK))
        self.log = self.tmp / "calls.jsonl"
        self.log.write_text("")
        self.env = {k: v for k, v in os.environ.items() if k not in ("BUILD_DIR", "PORT", "WXM_SIGNING_KEY")}
        # ota_1 holds Muse: a reinstall, which needs no backup.
        ota_1 = self.tmp / "ota_1.bin"
        ota_1.write_bytes(app_header("muse-gadget"))
        self.env.update(PATH=f"{stubs}{os.pathsep}{os.environ['PATH']}", HOME=str(self.tmp),
                        STUB_LOG=str(self.log), STUB_TABLE=str(self.table), MUSE_BENCH="1",
                        STUB_REGIONS=json.dumps({"0x820000": str(ota_1)}), PYTHONPATH=str(pythonpath),
                        STUB_WRITTEN=str(written))

    def flashed_image(self, *command: str) -> bytes:
        result = subprocess.run(["/bin/bash", *command], env=self.env, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return (Path(self.env["STUB_WRITTEN"]) / "0x820000.bin").read_bytes()

    def test_a_bench_flash_writes_the_bench_build(self) -> None:
        image = self.flashed_image(str(self.root / "tools/muse/board.sh"), "flash", "wg1200", PORT)
        self.assertEqual(image, muse_image(b"build-muse-wxm-wg1200-bench"))

    def test_the_helper_on_its_own_installs_the_bench_build(self) -> None:
        image = self.flashed_image(str(self.root / "tools/wg1200_dualboot.sh"), "install", PORT)
        self.assertEqual(image, muse_image(b"build-muse-wxm-wg1200-bench"))


if __name__ == "__main__":
    unittest.main()
