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
# backup of this chip with everything it writes matches the unit. The work on
# the unit is tools/wg1200_unit.py's, over one esptool connection per command,
# so the unit checked is the unit written.

set -euo pipefail
umask 077   # backups hold the unit's certificate, NVS and NVS key: private

CMD=${1:-help}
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

# Signs the build's image with WXM_SIGNING_KEY into $1 (default: the build
# directory's muse-gadget-signed.bin) and prints its path; without a key, prints
# the build's image.
sign_if_key_set() {
    local src_bin="$BUILD_DIR/muse-gadget-unsigned.bin"
    [ -f "$src_bin" ] || src_bin="$BUILD_DIR/muse-gadget.bin"
    if [ -n "$SIGNING_KEY" ]; then
        [ -f "$SIGNING_KEY" ] || { echo "Error: WXM_SIGNING_KEY not found at $SIGNING_KEY" >&2; exit 1; }
        local signed_bin="${1:-$BUILD_DIR/muse-gadget-signed.bin}"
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

UNIT=("python3" "$ROOT/tools/wg1200_unit.py")

case "$CMD" in
    backup)
        check_backup_dir
        activate_idf
        TARGET_PORT=$(resolve_port "${2:-}")
        "${UNIT[@]}" backup "$TARGET_PORT" "$BAUD" "$BACKUP_DIR"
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
        if ! "${UNIT[@]}" check-table "$BUILD_DIR/partition_table/partition-table.bin" installed; then
            echo "Error: $BUILD_DIR/partition_table/partition-table.bin isn't the WG1200 dual-boot table; build it with 'tools/muse/board.sh build wg1200'." >&2
            exit 1
        fi
        check_fits "$BUILD_DIR/partition_table/partition-table.bin" 0x1000 "partition table's sector at 0xC000"
        # This install's own signed copy: another install sharing the build
        # directory can't replace it between the check and the write.
        SIGN_DIR=$(mktemp -d)
        trap 'rm -rf "$SIGN_DIR"' EXIT
        IMAGE_TO_FLASH=$(sign_if_key_set "$SIGN_DIR/muse-gadget-signed.bin")
        check_fits "$IMAGE_TO_FLASH" 0x400000 "ota_1 partition at 0x820000"
        WG1200_SCRIPT="$0" "${UNIT[@]}" install "$TARGET_PORT" "$BAUD" \
            "$BUILD_DIR/partition_table/partition-table.bin" "$IMAGE_TO_FLASH" "$BACKUP_DIR"
        ;;

    boot-weatherxm)
        check_build_dir
        activate_idf
        TARGET_PORT=$(resolve_port "${2:-}")
        "${UNIT[@]}" boot-weatherxm "$TARGET_PORT" "$BAUD"
        ;;

    boot-muse)
        check_build_dir
        activate_idf
        TARGET_PORT=$(resolve_port "${2:-}")
        "${UNIT[@]}" boot-muse "$TARGET_PORT" "$BAUD"
        ;;

    *)
        echo "Usage: $0 {backup|build|install|boot-weatherxm|boot-muse} [port|serial-number]"
        exit 1
        ;;
esac
