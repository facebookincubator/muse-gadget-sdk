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
# Every command that writes to the unit (and backup, before it saves anything)
# first reads its partition table and stops unless it is the stock WG1200
# table, or that table with muse_nvs. install also stops, before esptool runs,
# unless each file it writes fits where it goes, and when ota_1 holds anything
# but Muse (stock WeatherXM firmware, which the unit may be running) unless a
# backup of everything it writes matches the unit.

set -euo pipefail
umask 077   # backups hold the unit's certificate, NVS and NVS key: private

CMD=${1:-help}
# What this run reads from the unit and the boot selector it writes: a fresh
# directory each run, never a file left by, or shared with, another run or
# another unit.
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
ROOT=$(cd "$(dirname "$0")/.." && pwd)
CHECKOUT=$(cd -P "$ROOT/.." && pwd)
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

# Whether the partition table in file $1 is partitions_wg1200_dualboot.csv's:
# with $2 = installed only the whole dual-boot table, otherwise also the stock
# WG1200 table (the CSV without muse_nvs). Entries are compared whole, flags
# included, in any order. On a mismatch it prints what it found.
table_matches() {
    python3 - "$1" "$ROOT/partitions_wg1200_dualboot.csv" "$2" << 'PY'
import hashlib, struct, sys

TYPES = {"app": 0x00, "data": 0x01}
SUBTYPES = {
    0x00: {"factory": 0x00, "test": 0x20, **{f"ota_{n}": 0x10 + n for n in range(16)}},
    0x01: {"ota": 0x00, "phy": 0x01, "nvs": 0x02, "coredump": 0x03, "nvs_keys": 0x04,
           "efuse": 0x05, "undefined": 0x06, "fat": 0x81, "spiffs": 0x82, "littlefs": 0x83},
}
FLAGS = {"encrypted": 1, "readonly": 2}

def number(text):
    scale = {"K": 1 << 10, "M": 1 << 20}.get(text[-1:].upper(), 1)
    return int(text[:-1] if scale > 1 else text, 0) * scale

layout = []   # (label, type, subtype, offset, size, flags), as gen_esp32part writes them
for line in open(sys.argv[2]):
    fields = [f.strip() for f in line.split("#", 1)[0].split(",")] + [""]
    if len(fields) < 6:
        continue
    label, ptype, subtype, offset, size, flags = fields[:6]
    ptype = TYPES[ptype] if ptype in TYPES else number(ptype)
    names = SUBTYPES.get(ptype, {})
    subtype = names[subtype] if subtype in names else number(subtype or "0x06")   # blank: undefined
    flags = sum(FLAGS[f.strip()] for f in flags.split(":") if f.strip())
    layout.append((label, ptype, subtype, number(offset), number(size), flags))

table = open(sys.argv[1], "rb").read()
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

wanted = [layout] if sys.argv[3] == "installed" else [[p for p in layout if p[0] != "muse_nvs"], layout]
if entry != b"\xff" * 32 or sorted(found) not in [sorted(w) for w in wanted]:
    shown = ", ".join(f"{p[0]} {p[3]:#x}+{p[4]:#x}" for p in found) if entry == b"\xff" * 32 else ""
    sys.exit("found: " + (shown or "no valid partition table"))
PY
}

# Stops unless file $1 is no bigger than $2 bytes, the room at its offset: an
# image past ota_1's end would overwrite nvs_key at 0xC20000, a table past its
# sector esp_secure_cert at 0xD000.
check_fits() {
    local size
    size=$(wc -c < "$1" | tr -d ' ')
    if [ "$size" -gt "$(($2))" ]; then
        echo "Error: $1 is $size bytes, more than the $3 holds ($(($2)) bytes); nothing written." >&2
        exit 1
    fi
}

# Reads $2 bytes at $1 from the unit into the new file $3, all of them, or
# stops with nothing written; $4 names the region.
read_region() {
    rm -f "$3"
    if ! python3 -m esptool --chip esp32s3 -p "$TARGET_PORT" -b "$BAUD" --no-stub read_flash \
        "$1" "$2" "$3" >&2 || [ "$(wc -c < "$3" 2>/dev/null | tr -d ' ')" != "$(($2))" ]; then
        echo "Error: could not read $4 ($1) on $TARGET_PORT; nothing written." >&2
        exit 1
    fi
}

# The partition table on the unit, read before anything is written: the stock
# WG1200 table or, once Muse is installed, the dual-boot one ($1 = installed:
# only that). Any other board, or a WG1200 laid out some other way, gets
# nothing written. The table stays in $WORK/table.bin.
check_layout() {
    local table="$WORK/table.bin"
    read_region 0x00C000 0x1000 "$table" "the partition table"
    if ! table_matches "$table" "${1:-}"; then
        if [ "${1:-}" = installed ]; then
            echo "Error: the board on $TARGET_PORT has no WG1200 dual-boot partition table (not a WG1200, or Muse isn't installed on it); nothing written." >&2
        else
            echo "Error: the board on $TARGET_PORT has no WG1200 partition table; nothing written. With several boards attached, pass the WG1200's port." >&2
        fi
        exit 1
    fi
}

# The slot otadata file $1 boots, as the bootloader picks it: the valid entry
# (CRC, not INVALID or ABORTED) with the highest sequence number; none: factory.
active_slot() {
    python3 - "$1" << 'PY'
import binascii, struct, sys

data = open(sys.argv[1], "rb").read()
best = None
for at in (0x0000, 0x1000):
    seq, _, state, crc = struct.unpack_from("<I20sII", data, at)
    valid = seq != 0xFFFFFFFF and crc == binascii.crc32(struct.pack("<I", seq), 0xFFFFFFFF) & 0xFFFFFFFF
    if valid and state not in (3, 4) and (best is None or seq > best):
        best = seq
print("factory" if best is None else f"ota_{(best - 1) % 2}")
PY
}

# The project name in the app image header in file $1 (its esp_app_desc_t), or
# nothing if it isn't an app image.
app_project() {
    python3 - "$1" << 'PY'
import struct, sys

b = open(sys.argv[1], "rb").read()
if len(b) >= 0x70 and b[0] == 0xE9 and struct.unpack_from("<I", b, 0x20)[0] == 0xABCD5432:
    name = b[0x50:0x70].split(b"\0", 1)[0]
    print("".join(chr(c) if 0x20 < c < 0x7F else "?" for c in name))
PY
}

# The unit's base MAC address, its chip's own identity (esptool read_mac), or
# stops with nothing written.
unit_mac() {
    local out mac
    out=$(python3 -m esptool --chip esp32s3 -p "$TARGET_PORT" -b "$BAUD" --no-stub read_mac) || out=
    mac=$(printf '%s\n' "$out" | sed -n -E 's/^MAC:[[:space:]]+([0-9a-f]{2}(:[0-9a-f]{2}){5})[[:space:]]*$/\1/p' | sort -u)
    case "$mac" in
        ??:??:??:??:??:??) echo "$mac" ;;
        *) echo "Error: could not read the MAC address on $TARGET_PORT; nothing written." >&2; exit 1 ;;
    esac
}

# The newest backup of this unit in BACKUP_DIR holding everything install
# writes as the unit holds it now: its files match its SHA256SUMS, it was made
# from this chip (mac.txt) and its partition table and otadata are the ones
# just read ($WORK), and the unit's ota_1 verifies against its ota_1.bin.
# Prints its directory, or fails.
verified_backup() {
    local dir
    while IFS= read -r dir; do
        dir=${dir%/}
        case "$dir" in *.partial) continue ;; esac
        [ -d "$dir" ] || continue
        if ! python3 - "$dir" "$WORK/mac.txt" "$WORK/table.bin" "$WORK/otadata.bin" << 'PY'
import hashlib, os, sys

d, mac, table, otadata = sys.argv[1:]
sizes = {"mac.txt": 18, "partition-table.bin": 0x1000, "otadata.bin": 0x2000, "ota_1.bin": 0x400000}
try:
    listed = {}
    for line in open(os.path.join(d, "SHA256SUMS")).read().splitlines():
        digest, name = line.split("  ", 1)
        listed[name] = digest
    for name, digest in listed.items():
        if os.sep in name or hashlib.sha256(open(os.path.join(d, name), "rb").read()).hexdigest() != digest:
            sys.exit(f"{name} doesn't match SHA256SUMS")
    for name, size in sizes.items():
        if name not in listed or os.path.getsize(os.path.join(d, name)) != size:
            sys.exit(f"no {name}")
except (OSError, ValueError) as e:
    sys.exit(f"no complete SHA256SUMS ({e.__class__.__name__})")
if open(os.path.join(d, "mac.txt"), "rb").read() != open(mac, "rb").read():
    sys.exit("it is another chip's (its mac.txt differs)")
for name, now in (("partition-table.bin", table), ("otadata.bin", otadata)):
    if open(os.path.join(d, name), "rb").read() != open(now, "rb").read():
        sys.exit(f"its {name} isn't the unit's now")
PY
        then
            echo "Not using backup $dir (above)." >&2
            continue
        fi
        if python3 -m esptool --chip esp32s3 -p "$TARGET_PORT" -b "$BAUD" --no-stub verify_flash \
            0x820000 "$dir/ota_1.bin" >&2; then
            echo "$dir"
            return 0
        fi
        echo "Not using backup $dir: the unit's ota_1 doesn't match its ota_1.bin." >&2
    done < <(printf '%s\n' "$BACKUP_DIR"/*/ | sort -r)
    return 1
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
    if ! python3 -m esptool --chip esp32s3 -p "$TARGET_PORT" -b "$BAUD" --no-stub read_flash \
        "$offset" "$size" "$out" || [ "$(wc -c < "$out" | tr -d ' ')" != "$((size))" ]; then
        echo "Error: reading $offset failed; incomplete backup left in ${out%/*}." >&2
        exit 1
    fi
}

case "$CMD" in
    backup)
        check_backup_dir
        activate_idf
        TARGET_PORT=$(resolve_port "${2:-}")
        check_layout
        mkdir -p "$BACKUP_DIR"
        chmod 700 "$BACKUP_DIR"
        # A new directory each time, so no backup replaces another unit's or an
        # earlier one; it keeps its .partial suffix until every read succeeded.
        SAVED="$BACKUP_DIR/$(date -u +%Y%m%dT%H%M%SZ)"
        if [ -e "$SAVED" ] || [ -e "$SAVED.partial" ]; then
            echo "Error: a backup from this second exists; run the backup again." >&2
            exit 1
        fi
        OUT="$SAVED.partial"
        mkdir "$OUT"
        # The chip the backup is of: install takes only this chip's backup.
        MAC=$(unit_mac)
        echo "$MAC" > "$OUT/mac.txt"
        echo "Backing up WG1200 identity and boot partitions from $TARGET_PORT to $SAVED..."
        backup_region 0x000000 0x16000 "$OUT/low_flash_0x0_to_0x16000.bin"
        backup_region 0x00C000 0x01000 "$OUT/partition-table.bin"
        backup_region 0x00D000 0x02000 "$OUT/esp_secure_cert.bin"
        backup_region 0x00F000 0x04000 "$OUT/nvs.bin"
        backup_region 0x013000 0x02000 "$OUT/otadata.bin"
        backup_region 0x015000 0x01000 "$OUT/phy_init.bin"
        backup_region 0xC20000 0x01000 "$OUT/nvs_key.bin"
        # The app slot install writes: stock firmware may run from it.
        backup_region 0x820000 0x400000 "$OUT/ota_1.bin"
        python3 - "$OUT" << 'PY'
import hashlib, os, sys

d = sys.argv[1]
names = sorted(n for n in os.listdir(d) if n.endswith(".bin") or n == "mac.txt")
with open(os.path.join(d, "SHA256SUMS"), "w") as f:
    for name in names:
        f.write(f"{hashlib.sha256(open(os.path.join(d, name), 'rb').read()).hexdigest()}  {name}\n")
PY
        mv "$OUT" "$SAVED"
        echo "Backup saved in $SAVED"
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
        if ! table_matches "$BUILD_DIR/partition_table/partition-table.bin" installed; then
            echo "Error: $BUILD_DIR/partition_table/partition-table.bin isn't the WG1200 dual-boot table; build it with 'tools/muse/board.sh build wg1200'." >&2
            exit 1
        fi
        check_fits "$BUILD_DIR/partition_table/partition-table.bin" 0x1000 "partition table's sector at 0xC000"
        IMAGE_TO_FLASH=$(sign_if_key_set)
        check_fits "$IMAGE_TO_FLASH" 0x400000 "ota_1 partition at 0x820000"
        OTADATA_OTA1="$WORK/otadata_ota1.bin"
        make_otadata_slot 1 "$OTADATA_OTA1"
        check_layout
        # What the unit boots now, and what install would overwrite in ota_1.
        read_region 0x013000 0x2000 "$WORK/otadata.bin" "otadata"
        ACTIVE=$(active_slot "$WORK/otadata.bin")
        read_region 0x820000 0x120 "$WORK/ota1_hdr.bin" "ota_1's image header"
        OTA1_PROJECT=$(app_project "$WORK/ota1_hdr.bin")
        echo "The unit boots $ACTIVE; ota_1 holds ${OTA1_PROJECT:-no app image}."
        if [ "$OTA1_PROJECT" != "muse-gadget" ]; then
            if [ "$ACTIVE" = ota_1 ]; then
                echo "The unit runs ${OTA1_PROJECT:-its firmware} from ota_1: install replaces it with Muse, and boot-weatherxm then boots ota_0 or factory."
            fi
            MAC=$(unit_mac)
            echo "$MAC" > "$WORK/mac.txt"
            if ! BACKUP=$(verified_backup); then
                echo "Error: install overwrites ota_1 (${OTA1_PROJECT:-no app image}), and no backup in $BACKUP_DIR holds this unit's ota_1, otadata and partition table as they are now. Run '$0 backup' first; nothing written." >&2
                exit 1
            fi
            echo "Backup of everything install writes, checked against the unit: $BACKUP"
        fi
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
        # This unit's ota_0 header, read now and whole: WeatherXM's image there
        # boots ota_0, anything else factory.
        read_region 0x420000 0x120 "$WORK/ota0_hdr.bin" "ota_0's image header"
        case "$(app_project "$WORK/ota0_hdr.bin" | tr '[:upper:]' '[:lower:]')" in
            wg1*|weatherxm*|wxm*) SLOT=0 ;;
            *) SLOT=-1 ;;
        esac
        OTADATA_WXM="$WORK/otadata_wxm.bin"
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
        check_layout installed
        OTADATA_OTA1="$WORK/otadata_ota1.bin"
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
