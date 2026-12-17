#!/usr/bin/env bash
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

# Build, flash or monitor one of the bench boards, each in its own build-<board>
# directory (outside the tree, see below) with its own sdkconfig.
#
# Usage: board.sh BOARD [build|flash|monitor|flash-monitor] [PORT]
#
#   devkit     ESP32-C5 DevKitC-1 (status LED, no display)
#   ideaspark  ideaspark ESP32 with a 1.9 inch ST7789 display
#   c3-oled-042
#              ESP32-C3 with a 0.42 inch 72x40 OLED status screen
#   m5stack-corematrix
#              M5Stack CoreMatrix (ESP32-C61) with a 16x16 LED matrix status
#   esp32-2432s028
#              ESP32-2432S028 Cheap Yellow Display with a 240x320 status screen
#   olighker-esp32-aio-01-epd420-4c-muse
#              OLIGHKER display-only ESP32 with a 400x300 four-ink e-paper
#   sensecap-indicator
#              Seeed SenseCAP Indicator (ESP32-S3) with a 4 inch display
#   home-assistant-voice
#              Home Assistant Voice PE (ESP32-S3), push-to-talk voice chat
#   seeed-respeaker-lite
#              reSpeaker Lite with XIAO ESP32-S3 (experimental voice profile)
#   seeed-respeaker-xvf3800
#              reSpeaker XVF3800 with XIAO ESP32-S3 (experimental voice profile)
#   reterminal-e1001
#              Seeed reTerminal E1001 (ESP32-S3) with a 7.5 inch e-paper
#   reterminal-e1002
#              Seeed reTerminal E1002 (ESP32-S3) with a 7.3 inch colour e-paper
#   reterminal-e1002-daily
#              The E1002 for a once-a-morning update: deep sleep outside a
#              morning window, buttons wake it (main/daily_wake.h)
#   reterminal-e1003
#              Seeed reTerminal E1003 (ESP32-S3) with a 10.3 inch e-paper
#   reterminal-sticky
#              Seeed reTerminal Sticky (ESP32-S3) with a 3.97 inch e-paper
#   reterminal-sticky-link
#              Seeed reTerminal Sticky with a Link-only status screen
#   c6-nopsram ESP32-C6 devkit without PSRAM (status LED on GPIO8, no display)
#   espressif-s3-devkitc-1
#              ESP32-S3-DevKitC-1 v1.1 N8R8 (status LED, no display)
#   waveshare-c6-lcd-147
#              Waveshare ESP32-C6-LCD-1.47 with a 172x320 status screen
#   waveshare-s3-epaper-154
#              Waveshare ESP32-S3-1.54inch-ePaper V2 with a 200x200 e-paper
#   waveshare-s3-epaper-154g
#              Waveshare ESP32-S3-ePaper-1.54G with a 200x200 four-colour e-paper
#   waveshare-s3-lcd-35
#              Waveshare ESP32-S3-Touch-LCD-3.5 with a 320x480 status screen
#
# The action defaults to build. Without PORT, flash and monitor use the only
# matching serial port, if there is exactly one.
set -euo pipefail
umask 077   # build outputs and images hold the SDK token: private

usage() { sed -n '16,65p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit "${1:-0}"; }

[ $# -ge 1 ] || usage 2
case "$1" in -h|--help) usage ;; esac
BOARD="$1"
ACTION="${2:-build}"
PORT="${3:-}"

PROJECT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEFAULTS="sdkconfig.defaults"

# Board: target, overlay (loaded last) and the ports its USB bridge shows up as.
case "$BOARD" in
  devkit)
    TARGET=esp32c5
    PORTS="/dev/cu.usbmodem* /dev/ttyACM*"
    ;;
  c6-nopsram)
    TARGET=esp32c6
    DEFAULTS="$DEFAULTS;devices/sdkconfig.c6-nopsram"
    PORTS="/dev/cu.usbmodem* /dev/ttyACM*"
    ;;
  ideaspark|sensecap-indicator)
    [ "$BOARD" = ideaspark ] && TARGET=esp32 || TARGET=esp32s3
    DEFAULTS="$DEFAULTS;devices/sdkconfig.$BOARD"
    # CH340 bridge. The SenseCAP Indicator's RP2040 shows up as a usbmodem, not here.
    PORTS="/dev/cu.usbserial-* /dev/cu.wchusbserial* /dev/ttyUSB*"
    ;;
  c3-oled-042)
    TARGET=esp32c3
    DEFAULTS="$DEFAULTS;devices/sdkconfig.$BOARD"
    # The C3's own USB-Serial-JTAG (no UART bridge on this board).
    PORTS="/dev/cu.usbmodem* /dev/ttyACM*"
    ;;
  m5stack-corematrix)
    TARGET=esp32c61
    DEFAULTS="$DEFAULTS;devices/sdkconfig.$BOARD"
    # The C61's own USB-Serial-JTAG.
    PORTS="/dev/cu.usbmodem* /dev/ttyACM*"
    ;;
  esp32-2432s028|olighker-esp32-aio-01-epd420-4c-muse)
    TARGET=esp32
    DEFAULTS="$DEFAULTS;devices/sdkconfig.$BOARD"
    # CH340 bridge.
    PORTS="/dev/cu.usbserial-* /dev/cu.wchusbserial* /dev/ttyUSB*"
    ;;
  reterminal-e1001|reterminal-e1002|reterminal-e1003)
    TARGET=esp32s3
    DEFAULTS="$DEFAULTS;devices/sdkconfig.$BOARD"
    PORTS="/dev/cu.usbserial-* /dev/cu.wchusbserial* /dev/ttyUSB*"
    ;;
  reterminal-e1002-daily)
    TARGET=esp32s3
    DEFAULTS="$DEFAULTS;devices/sdkconfig.reterminal-e1002;devices/sdkconfig.$BOARD"
    PORTS="/dev/cu.usbserial-* /dev/cu.wchusbserial* /dev/ttyUSB*"
    ;;
  reterminal-sticky)
    TARGET=esp32s3
    DEFAULTS="$DEFAULTS;devices/sdkconfig.muse;devices/sdkconfig.$BOARD"
    PORTS="/dev/cu.usbserial-* /dev/cu.wchusbserial* /dev/ttyUSB* /dev/cu.usbmodem* /dev/ttyACM*"
    ;;
  reterminal-sticky-link)
    TARGET=esp32s3
    DEFAULTS="$DEFAULTS;devices/sdkconfig.$BOARD"
    PORTS="/dev/cu.usbserial-* /dev/cu.wchusbserial* /dev/ttyUSB* /dev/cu.usbmodem* /dev/ttyACM*"
    ;;
  home-assistant-voice|seeed-respeaker-lite|seeed-respeaker-xvf3800)
    TARGET=esp32s3
    DEFAULTS="$DEFAULTS;devices/sdkconfig.$BOARD"
    # The S3's own USB-Serial-JTAG, which looks like a DevKitC-1's; check
    # which board is on the port before flashing.
    PORTS="/dev/cu.usbmodem* /dev/ttyACM*"
    ;;
  waveshare-c6-lcd-147)
    TARGET=esp32c6
    DEFAULTS="$DEFAULTS;devices/sdkconfig.$BOARD"
    # The C6's own USB-Serial-JTAG.
    PORTS="/dev/cu.usbmodem* /dev/ttyACM*"
    ;;
  espressif-s3-devkitc-1)
    TARGET=esp32s3
    DEFAULTS="$DEFAULTS;devices/sdkconfig.$BOARD"
    # The "ESP32-S3 USB Port", the chip's own USB-Serial-JTAG. The
    # USB-to-UART port works too; pass it explicitly.
    PORTS="/dev/cu.usbmodem* /dev/ttyACM*"
    ;;
  waveshare-s3-epaper-154|waveshare-s3-epaper-154g|waveshare-s3-lcd-35)
    TARGET=esp32s3
    DEFAULTS="$DEFAULTS;devices/sdkconfig.$BOARD"
    # The S3's own USB-Serial-JTAG.
    PORTS="/dev/cu.usbmodem* /dev/ttyACM*"
    ;;
  *) echo "error: unknown board '$BOARD'" >&2; usage 2 ;;
esac

case "$ACTION" in
  build|flash|flash-monitor|monitor) ;;   # flash-monitor: flash, then the monitor
  *) echo "error: unknown action '$ACTION'" >&2; usage 2 ;;
esac

# ESP-IDF: its `export` lines only, never `. export.sh` (tools/idf_env.sh: its bash completion runs idf.py)
# shellcheck source=SCRIPTDIR/idf_env.sh
. "$PROJECT/tools/idf_env.sh"
idf_env_activate "${IDF_EXPORT:-}" || {
  echo "error: idf.py not found; install ESP-IDF v6.0.3 (or set IDF_EXPORT to its export.sh)" >&2; exit 1; }

PORT_ARGS=()
if [ "$ACTION" != build ]; then
  if [ -z "$PORT" ]; then
    # shellcheck disable=SC2086
    FOUND=($(ls $PORTS 2>/dev/null || true))
    if [ "${#FOUND[@]}" -ne 1 ]; then
      echo "error: pass the port; found ${#FOUND[@]} candidate(s): ${FOUND[*]:-none}" >&2
      exit 1
    fi
    PORT="${FOUND[0]}"
  fi
  echo ">> $BOARD on $PORT"
  PORT_ARGS=(-p "$PORT")
fi

# The SDK token comes from the protected fragment (MUSE_SDK_TOKEN_FRAGMENT),
# never from a file in the tree, and the build directory, whose generated
# config and images hold it, lives outside the checkout, private, under
# ~/.cache/muse-gadgets/builds/<checkout>-<cksum>/ (MUSE_BUILD_ROOT); AGENTS.md,
# Muse Gadgets SDK token. A build takes the fragment's token even when its
# build directory was configured with another, or none when the fragment is
# gone, whatever another defaults file sets, and says which its image holds
# (tools/sdk_token.sh). build and flash stop on an image holding a token it
# wasn't given (the monitor's own build-and-flash keys don't check: flash with
# flash). Build output and the board's console are passed through with any
# token masked.
# shellcheck source=SCRIPTDIR/sdk_token.sh
. "$PROJECT/tools/sdk_token.sh"
TOKEN_FRAGMENT="$(sdk_token_fragment "$PROJECT")"
sdk_token_fragment_ok "$TOKEN_FRAGMENT" || exit 1
BUILD_ROOT="$(muse_build_root "$PROJECT")" || exit 1
BUILD_DIR="$BUILD_ROOT/build-$BOARD"
muse_outside_checkout "$PROJECT" "$BUILD_DIR" || exit 1   # a link in the build root, maybe
TOKEN_DEFAULTS="$(sdk_token_defaults "$TOKEN_FRAGMENT" "$BUILD_DIR")" ||
  { echo "error: couldn't set up the SDK token for $BUILD_DIR" >&2; exit 1; }
DEFAULTS="$DEFAULTS$TOKEN_DEFAULTS"
echo ">> build directory $BUILD_DIR"
[ -d "$BUILD_DIR" ] && chmod -R go= "$BUILD_DIR"   # one made before umask 077 (or by hand): private too
cd "$PROJECT"
idf_env_guard "$PROJECT"
BOARD_IDF_ARGS=(-B "$BUILD_DIR" -DIDF_TARGET="$TARGET" -DSDKCONFIG="$BUILD_DIR/sdkconfig"
  -DSDKCONFIG_DEFAULTS="$DEFAULTS" ${PORT_ARGS[@]+"${PORT_ARGS[@]}"})
# Before the monitor too: its own build-and-flash keys build this directory.
sdk_token_sync "$BUILD_DIR" "$TOKEN_FRAGMENT" ||
  { echo "error: couldn't take the old SDK token out of $BUILD_DIR/sdkconfig" >&2; exit 1; }
# --no-hints: without it idf.py keeps its own copy of the output, unmasked, in the build's log/.
idf() { idf.py --no-hints "${BOARD_IDF_ARGS[@]}" "$@" 2>&1 | sed -E 's/mgst_[A-Za-z0-9_-]{6,}/mgst_<masked>/g'; }
if [ "$ACTION" != monitor ]; then
  # Built and checked before anything is flashed.
  idf build || exit
  echo ">> $(sdk_token_status "$BUILD_DIR" "$TOKEN_FRAGMENT")"
  sdk_token_check "$BUILD_DIR" "$TOKEN_FRAGMENT" || exit 1
  [ "$ACTION" = build ] && exit 0
  idf flash || exit
  [ "$ACTION" = flash-monitor ] || exit 0
fi
# The monitor keeps the terminal for its keys; everything else it and idf.py
# print comes through tools/redact.py, masked a whole line at a time (a line
# shows once it ends), and --no-hints keeps idf.py from logging it unmasked.
idf.py --no-hints "${BOARD_IDF_ARGS[@]}" monitor 2>&1 | python3 "$PROJECT/tools/redact.py"
