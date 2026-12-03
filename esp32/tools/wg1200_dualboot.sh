#!/bin/bash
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

# Non-destructive dual-boot helper for the WeatherXM WG1200 gateway:
#
# Preserves untouched:
#   - bootloader      (0x000000, 48 KB)
#   - esp_secure_cert (0x00D000, 8 KB)   - X.509 station identity
#   - nvs             (0x00F000, 16 KB)  - encrypted WeatherXM NVS
#   - phy_init        (0x015000, 4 KB)
#   - factory         (0x020000, 4 MB)   - WeatherXM factory firmware
#   - ota_0           (0x420000, 4 MB)   - WeatherXM active OTA firmware
#   - nvs_key         (0xC20000, 4 KB)   - WeatherXM NVS encryption key
#   - spiffs          (0xC21000, 3 MB)   - WeatherXM SPIFFS storage
#
# Writes only:
#   - partition-table (0x00C000, 4 KB)   - stock layout + muse_nvs at 0xF21000
#   - otadata         (0x013000, 8 KB)   - boot selector (ota_1 <-> ota_0/factory)
#   - ota_1           (0x820000, 4 MB)   - Muse Gadget firmware
#
# Before its first write, every command reads the unit's partition table and
# stops unless it is the stock WG1200 table, or that table with muse_nvs.

set -euo pipefail
umask 077   # backups hold the unit's certificate, NVS and NVS key: private

CMD=${1:-help}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
CHECKOUT=$(cd "$ROOT/.." && pwd -P)
# board.sh's build directory for the options set (MUSE_BENCH=1: the -bench one).
BUILD_DIR=${BUILD_DIR:-$("$ROOT/tools/muse/board.sh" dir wg1200)}
BACKUP_DIR=${BACKUP_DIR:-${XDG_DATA_HOME:-$HOME/.local/share}/muse-gadgets/wg1200-backups}
BAUD=${BAUD:-460800}
SIGNING_KEY=${WXM_SIGNING_KEY:-}

# The port given (or PORT), else the one WG1200 on USB; a USB serial number
# picks one of several.
resolve_port() {
    local pick=${1:-${PORT:-}}
    python3 "$ROOT/tools/muse/ports.py" wg1200 ${pick:+"$pick"}
}

real_path() { python3 -c 'import os, sys; print(os.path.realpath(sys.argv[1]))' "$1"; }

# The backups hold the unit's private certificate, NVS and NVS key: never in
# the checkout, which gets committed, copied and shared.
check_backup_dir() {
    case "$(real_path "$BACKUP_DIR")/" in
        "$CHECKOUT"/*)
            echo "Error: BACKUP_DIR $BACKUP_DIR is inside the checkout; keep the unit's backup outside it (default: ~/.local/share/muse-gadgets/wg1200-backups)." >&2
            exit 1 ;;
    esac
}

# Images and the files written beside them never go where git would track
# them: board.sh's build-* directories are ignored, the rest of the checkout
# isn't.
check_build_dir() {
    local dir
    dir=$(real_path "$BUILD_DIR")
    case "$dir/" in "$CHECKOUT"/*) ;; *) return 0 ;; esac
    if git -C "$CHECKOUT" rev-parse --is-inside-work-tree >/dev/null 2>&1 &&
        ! git -C "$CHECKOUT" check-ignore -q -- "$dir/muse-gadget.bin"; then
        echo "Error: BUILD_DIR $BUILD_DIR is a directory git tracks in the checkout; use board.sh's build directory or one outside the checkout." >&2
        exit 1
    fi
}

# The partition table on the unit, read before anything is written: the stock
# WG1200 table (partitions_wg1200_dualboot.csv without muse_nvs) or, once Muse
# is installed, the whole dual-boot table. Any other board, or a WG1200 laid
# out some other way, gets nothing written.
check_layout() {
    local table
    table=$(mktemp)
    if ! python3 -m esptool --chip esp32s3 -p "$TARGET_PORT" -b "$BAUD" --no-stub read_flash \
        0x00C000 0x1000 "$table"; then
        rm -f "$table"
        echo "Error: could not read the partition table on $TARGET_PORT; nothing written." >&2
        exit 1
    fi
    if ! python3 - "$table" "$ROOT/partitions_wg1200_dualboot.csv" << 'PY'
import hashlib, struct, sys

TYPES = {"app": 0x00, "data": 0x01}
SUBTYPES = {
    0x00: {"factory": 0x00, "test": 0x20, **{f"ota_{n}": 0x10 + n for n in range(16)}},
    0x01: {"ota": 0x00, "phy": 0x01, "nvs": 0x02, "coredump": 0x03, "nvs_keys": 0x04,
           "efuse": 0x05, "undefined": 0x06, "fat": 0x81, "spiffs": 0x82, "littlefs": 0x83},
}

def number(text):
    scale = {"K": 1 << 10, "M": 1 << 20}.get(text[-1:].upper(), 1)
    return int(text[:-1] if scale > 1 else text, 0) * scale

layout = []   # (label, type, subtype, offset, size), as gen_esp32part writes them
for line in open(sys.argv[2]):
    fields = [f.strip() for f in line.split("#", 1)[0].split(",")]
    if len(fields) < 5:
        continue
    label, ptype, subtype, offset, size = fields[:5]
    ptype = TYPES[ptype] if ptype in TYPES else number(ptype)
    names = SUBTYPES.get(ptype, {})
    subtype = names[subtype] if subtype in names else number(subtype or "0x06")   # blank: undefined
    layout.append((label, ptype, subtype, number(offset), number(size)))

table = open(sys.argv[1], "rb").read()
found, md5, entry = [], hashlib.md5(), b""
for at in range(0, len(table), 32):
    entry = table[at:at + 32]
    if entry[:2] == b"\xaa\x50":
        ptype, subtype, offset, size = struct.unpack_from("<BBII", entry, 2)
        found.append((entry[12:28].split(b"\0", 1)[0].decode("ascii", "replace"), ptype, subtype, offset, size))
        md5.update(entry)
    elif entry[:2] == b"\xeb\xeb" and entry[16:] == md5.digest():
        continue
    else:
        break   # the 0xFF end, or not a partition table

stock = [p for p in layout if p[0] != "muse_nvs"]
if found not in (stock, layout) or entry != b"\xff" * 32:
    sys.exit("isn't a WG1200: no stock WG1200 partition table at 0xC000")
PY
    then
        rm -f "$table"
        echo "Error: the board on $TARGET_PORT has no WG1200 partition table; nothing written. With several boards attached, pass the WG1200's port." >&2
        exit 1
    fi
    rm -f "$table"
}

activate_idf() {
    if ! command -v idf.py >/dev/null 2>&1; then
        for d in "$HOME/.espressif/esp-idf-v6.0.3" "${IDF_PATH:-}" "$HOME/esp/esp-idf-v6.0.3" "$HOME/esp/esp-idf-v6" "$HOME/esp/esp-idf" "$HOME/.platformio/packages/framework-espidf"; do
            if [ -n "$d" ] && [ -f "$d/export.sh" ]; then
                # shellcheck disable=SC1090
                . "$d/export.sh" >/dev/null 2>&1
                break
            fi
        done
    fi
    command -v idf.py >/dev/null 2>&1 || { echo "Error: idf.py not found in PATH; activate ESP-IDF v6.0.3 first." >&2; exit 1; }
}

make_otadata_slot() {
    local slot=$1
    local out=$2
    python3 - "$slot" "$out" << 'PY'
import sys, struct, binascii

slot = int(sys.argv[1])  # 0 for ota_0, 1 for ota_1, -1 for factory
out_path = sys.argv[2]

def make_entry(seq):
    seq_bytes = struct.pack("<I", seq)
    crc = binascii.crc32(seq_bytes, 0xFFFFFFFF) & 0xFFFFFFFF
    entry = struct.pack("<I20sII", seq, b"\xff" * 20, 0x00000002, crc)
    return entry + b"\xff" * (4096 - len(entry))

if slot < 0:
    data = b"\xff" * 8192
elif slot == 0:
    data = make_entry(3) + make_entry(2)
else:
    data = make_entry(1) + make_entry(2)

with open(out_path, "wb") as f:
    f.write(data)
PY
}

sign_if_key_set() {
    local src_bin="$BUILD_DIR/muse-gadget-unsigned.bin"
    [ -f "$src_bin" ] || src_bin="$BUILD_DIR/muse-gadget.bin"
    if [ -n "$SIGNING_KEY" ]; then
        [ -f "$SIGNING_KEY" ] || { echo "Error: WXM_SIGNING_KEY not found at $SIGNING_KEY" >&2; exit 1; }
        local signed_bin="$BUILD_DIR/muse-gadget-signed.bin"
        # Callers capture stdout as the image path, so espsecure.py's own output
        # goes to stderr. Command substitutions do not inherit `set -e` in
        # bash, so each step fails explicitly.
        espsecure.py sign_data --version 2 --keyfile "$SIGNING_KEY" --output "$signed_bin" "$src_bin" >&2 \
            || { echo "Error: signing $src_bin failed" >&2; exit 1; }
        espsecure.py verify_signature --version 2 --keyfile "$SIGNING_KEY" "$signed_bin" >&2 \
            || { echo "Error: signature check of $signed_bin failed" >&2; exit 1; }
        echo "$signed_bin"
    else
        echo "$BUILD_DIR/muse-gadget.bin"
    fi
}

# esptool v5 reads one region per read_flash call.
backup_region() {
    local offset=$1
    local size=$2
    local out=$3
    if [ -e "$out" ]; then chmod 600 "$out"; fi   # an older backup's file
    python3 -m esptool --chip esp32s3 -p "$TARGET_PORT" -b "$BAUD" --no-stub read_flash \
        "$offset" "$size" "$out"
    if [ "$(wc -c < "$out" | tr -d ' ')" != "$((size))" ]; then
        echo "Error: $out is not $((size)) bytes; backup incomplete." >&2
        exit 1
    fi
}

case "$CMD" in
    backup)
        check_backup_dir
        activate_idf
        TARGET_PORT=$(resolve_port "${2:-}")
        mkdir -p "$BACKUP_DIR"
        chmod 700 "$BACKUP_DIR"
        echo "Backing up WG1200 identity and boot partitions from $TARGET_PORT to $BACKUP_DIR..."
        backup_region 0x000000 0x16000 "$BACKUP_DIR/low_flash_0x0_to_0x16000.bin"
        backup_region 0x00C000 0x01000 "$BACKUP_DIR/partition-table.bin"
        backup_region 0x00D000 0x02000 "$BACKUP_DIR/esp_secure_cert.bin"
        backup_region 0x00F000 0x04000 "$BACKUP_DIR/nvs.bin"
        backup_region 0x013000 0x02000 "$BACKUP_DIR/otadata.bin"
        backup_region 0x015000 0x01000 "$BACKUP_DIR/phy_init.bin"
        backup_region 0xC20000 0x01000 "$BACKUP_DIR/nvs_key.bin"
        echo "Backup saved in $BACKUP_DIR"
        ;;

    build)
        check_build_dir
        "$ROOT/tools/muse/board.sh" build wg1200
        if [ -n "$SIGNING_KEY" ]; then
            activate_idf
            SIGNED=$(sign_if_key_set)
            echo "Signed WG1200 image written to $SIGNED"
        fi
        ;;

    install)
        check_build_dir
        activate_idf
        TARGET_PORT=$(resolve_port "${2:-}")
        if [ ! -f "$BUILD_DIR/muse-gadget.bin" ]; then
            echo "Error: $BUILD_DIR/muse-gadget.bin not found. Run '$0 build' (or 'tools/muse/board.sh build wg1200') first." >&2
            exit 1
        fi
        IMAGE_TO_FLASH=$(sign_if_key_set)
        OTADATA_OTA1="$BUILD_DIR/otadata_ota1.bin"
        make_otadata_slot 1 "$OTADATA_OTA1"
        check_layout
        echo "Installing dual-boot partition table (0xC000), otadata -> ota_1 (0x13000), and Muse -> ota_1 (0x820000) on $TARGET_PORT..."
        python3 -m esptool --chip esp32s3 -p "$TARGET_PORT" -b "$BAUD" --no-stub \
            --before default_reset --after hard_reset write_flash \
            0x00C000 "$BUILD_DIR/partition_table/partition-table.bin" \
            0x013000 "$OTADATA_OTA1" \
            0x820000 "$IMAGE_TO_FLASH"
        echo "Muse Gadget installed in ota_1 (0x820000); WeatherXM partitions (factory, ota_0, certs, NVS) untouched."
        ;;

    boot-weatherxm)
        check_build_dir
        activate_idf
        TARGET_PORT=$(resolve_port "${2:-}")
        check_layout
        mkdir -p "$BUILD_DIR"
        HDR_OTA0="$BUILD_DIR/ota0_hdr.bin"
        python3 -m esptool --chip esp32s3 -p "$TARGET_PORT" -b "$BAUD" --no-stub \
            read_flash 0x420000 0x120 "$HDR_OTA0" >/dev/null 2>&1 || true
        SLOT=$(python3 - "$HDR_OTA0" << 'PY'
import sys
try:
    b = open(sys.argv[1], "rb").read()
    proj = b[0x50:0x70].split(b"\x00", 1)[0].decode("ascii", "ignore").lower()
    print("0" if proj.startswith(("wg1", "weatherxm", "wxm")) else "-1")
except Exception:
    print("-1")
PY
)
        OTADATA_WXM="$BUILD_DIR/otadata_wxm.bin"
        make_otadata_slot "$SLOT" "$OTADATA_WXM"
        python3 -m esptool --chip esp32s3 -p "$TARGET_PORT" -b "$BAUD" --no-stub \
            --before default_reset --after hard_reset write_flash \
            0x013000 "$OTADATA_WXM"
        echo "WG1200 boot selector switched to WeatherXM ($([ "$SLOT" = "0" ] && echo ota_0 || echo factory))."
        ;;

    boot-muse)
        check_build_dir
        activate_idf
        TARGET_PORT=$(resolve_port "${2:-}")
        check_layout
        mkdir -p "$BUILD_DIR"
        OTADATA_OTA1="$BUILD_DIR/otadata_ota1.bin"
        make_otadata_slot 1 "$OTADATA_OTA1"
        python3 -m esptool --chip esp32s3 -p "$TARGET_PORT" -b "$BAUD" --no-stub \
            --before default_reset --after hard_reset write_flash \
            0x013000 "$OTADATA_OTA1"
        echo "WG1200 boot selector switched to Muse Gadget (ota_1)."
        ;;

    *)
        echo "Usage: $0 {backup|build|install|boot-weatherxm|boot-muse} [port|serial-number]"
        exit 1
        ;;
esac
