#!/bin/bash
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
# Every translation unit in src/shared compiled as the firmware compiles it
# (one object each, build.sh's include order: the GIGA Link setup fork first),
# then one relocatable link: a symbol two units both define fails here, as it
# would in the firmware's final link (e.g. a wrapper re-including a helper
# that has its own unit). Host compilers, synthetic only.
#   arduino-giga/tests/link_units/run_tests.sh
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
GIGA=$(cd "$HERE/../.." && pwd)
ROOT=$(cd "$GIGA/.." && pwd)
OUT=${GIGA_TEST_OUT:-"$ROOT/../build/host-native/link_units"}
CC=${CC:-cc}; CXX=${CXX:-c++}; LD=${LD:-ld}
rm -rf "$OUT" && mkdir -p "$OUT"
MG="$ROOT/esp32/components/muse_gadget_ble"
# The live call's units (tools/build.sh): the token-proof shim first, the
# protocol, ring, decoder and codec paths, and the same global switches.
INC=(-I"$GIGA/src/ble/include" -I"$MG" -I"$MG/include" -I"$ROOT/esp32/components/muse_vstream/include"
     -I"$ROOT/portable/mg_device_session/include" -I"$ROOT/xplat/tinyh264/src" -I"$ROOT/xplat/libsbc/include"
     -I"$ROOT/xplat/libsbc/src" -I"$ROOT/xplat/lc3fx/include" -I"$ROOT/xplat/lc3fx/src"
     -DMG_GIGA_BLE_GADGET=1 -DMG_WITH_LC3=1 -DMG_LC3_24K=0 -DSBC_MAX_CHANNELS=1 -DSBC_WITH_4SB=0 -DSBC_SMALL_CRC=1
     -DSBC_FAST_DCT=1 -DLC3_DEC_LTPF=0 -DLC3_DT_MASK=8 -DLC3_SR_MASK=6 -DTINYH264_CUSTOM_ALLOC=1
     -I"$ROOT/esp32/components/muse" -I"$ROOT/esp32/main" -I"$GIGA/third_party/giga_link_setup/include"
     -I"$ROOT/portable/mg_link_setup/include" -I"$ROOT/portable/mg_link_setup/src" -I"$ROOT/portable/mg_link_setup/src/crypto"
     -I"$ROOT/protocols" -I"$GIGA/third_party/cjson" -I"$GIGA/third_party/libwebp" -I"$GIGA/third_party/libwebp/src"
     -I"$GIGA/src" -DMGLS_RELEASE=1 -DMGLS_ENABLE_LOG=0)
n=0
for f in "$GIGA"/src/shared/*.c "$GIGA"/src/shared/video/*.c "$GIGA"/src/shared/codec/*.c; do
  "$CC" -std=gnu11 -w "${INC[@]}" -c "$f" -o "$OUT/$(basename "$f").o"; n=$((n+1))
done
for f in "$GIGA"/src/shared/*.cpp; do
  "$CXX" -std=gnu++17 -w "${INC[@]}" -I"$ROOT/esp32/components/noise_core/include" -c "$f" -o "$OUT/$(basename "$f").o"; n=$((n+1))
done
if ! "$LD" -r -o "$OUT/combined.o" "$OUT"/*.o 2>"$OUT/ld.log"; then
  grep -m20 "multiple definition" "$OUT/ld.log" || cat "$OUT/ld.log"
  echo "FAIL src/shared: $(grep -c 'multiple definition' "$OUT/ld.log" || true) duplicate definitions" >&2
  exit 1
fi
echo "PASS src/shared: $n translation units, no symbol defined twice"
