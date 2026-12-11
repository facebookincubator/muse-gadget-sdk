#!/bin/bash
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
# The live call's host tests: controls and call phases (GigaUiLogic.h,
# GigaCallLogic.h), the jack's DMA ring and its 16 to 48 kHz upsampler and
# limiter (GigaJackRing.h, GigaJackResample.h), and the H.264 picture path
# (muse_vdec + tinyh264 as the firmware builds them, GigaVideoBlit.h) on the
# SDK's own vectors.
#   arduino-giga/tests/live_call/run_tests.sh [--sanitize]
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
GIGA=$(cd "$HERE/../.." && pwd)
ROOT=$(cd "$GIGA/.." && pwd)
OUT=${GIGA_TEST_OUT:-"$ROOT/../build/host-live-call"}
CC=${CC:-cc}
CXX=${CXX:-c++}
SAN=()
[ "${1:-}" = "--sanitize" ] && SAN=(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
mkdir -p "$OUT"
# The firmware's global switches (tools/build.sh): the same structure layouts.
DEFS=(-DMG_GIGA_BLE_GADGET=1 -DMG_WITH_LC3=1 -DMG_LC3_24K=0 -DSBC_MAX_CHANNELS=1 -DSBC_WITH_4SB=0 -DSBC_SMALL_CRC=1
      -DSBC_FAST_DCT=1 -DLC3_DEC_LTPF=0 -DLC3_DT_MASK=8 -DLC3_SR_MASK=6 -DTINYH264_CUSTOM_ALLOC=1)
echo "== controls and call phases"
"$CXX" -std=c++17 -O1 -g -Wall -Wextra -Werror ${SAN[@]+"${SAN[@]}"} -I"$GIGA/src" "$HERE/test_call_logic.cpp" -o "$OUT/call_logic"
"$OUT/call_logic"
echo "== the jack's DMA ring (simulated DMA)"
"$CXX" -std=c++17 -O1 -g -Wall -Wextra -Werror ${SAN[@]+"${SAN[@]}"} -I"$GIGA/src" "$HERE/test_jack_ring.cpp" -o "$OUT/jack_ring"
"$OUT/jack_ring"
echo "== the jack's 16 to 48 kHz upsampler"
"$CXX" -std=c++17 -O1 -g -Wall -Wextra -Werror ${SAN[@]+"${SAN[@]}"} -I"$GIGA/src" "$HERE/test_jack_resample.cpp" -o "$OUT/jack_resample"
"$OUT/jack_resample"
echo "== H.264 call picture: decode, convert, scale (the SDK's vectors)"
VINC=(-I"$GIGA/src" -I"$ROOT/esp32/components/muse" -I"$ROOT/esp32/components/muse_vstream/include" -I"$ROOT/xplat/tinyh264/src")
mkdir -p "$OUT/video"
rm -f "$OUT"/video/*.o
for f in "$ROOT"/xplat/tinyh264/src/*.c "$ROOT/esp32/components/muse/muse_vdec.c" "$ROOT/esp32/components/muse/muse_vdec_same.c" \
         "$ROOT/esp32/components/muse_vstream/muse_vstream.c"; do
  "$CC" -std=gnu11 -O2 -g -w ${SAN[@]+"${SAN[@]}"} "${DEFS[@]}" "${VINC[@]}" -c "$f" -o "$OUT/video/$(basename "$f" .c).o"
done
"$CXX" -std=c++17 -O1 -g -Wall -Wextra -Werror ${SAN[@]+"${SAN[@]}"} "${DEFS[@]}" "${VINC[@]}" "$HERE/test_video.cpp" "$OUT"/video/*.o \
  -o "$OUT/video_blit"
"$OUT/video_blit" "$ROOT/esp32/tests/vectors/h264"
