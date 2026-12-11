#!/bin/bash
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
# Caption wrapping/scroll model + actual input path with a synthetic touch controller.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
GIGA=$(cd "$HERE/../.." && pwd)
ROOT=$(cd "$GIGA/.." && pwd)
OUT=${GIGA_TEST_OUT:-"$ROOT/../build/host-native/caption_scroll"}
CXX=${CXX:-c++}
SAN=();[[ ${1:-} == --sanitize ]] && SAN=(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
mkdir -p "$OUT"
FLAGS=(-std=c++17 -fno-exceptions -fno-rtti -Wall -Wextra -Werror -O1 -g "${SAN[@]}")
"$CXX" "${FLAGS[@]}" -I"$GIGA/src" "$HERE/test_scroll.cpp" -o "$OUT/test_scroll"
"$OUT/test_scroll"
"$CXX" "${FLAGS[@]}" -I"$HERE/compat" -I"$GIGA/src" \
  -I"$GIGA/third_party/giga_link_setup/include" -I"$ROOT/portable/mg_link_setup/include" \
  -I"$ROOT/portable/mg_link_setup/src" -I"$ROOT/protocols" \
  "$HERE/test_input.cpp" "$GIGA/src/GigaInput.cpp" -o "$OUT/test_input"
"$OUT/test_input"
