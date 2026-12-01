#!/bin/bash
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
# Synthetic correlation/large-envelope regression suite. No device or network.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
GIGA=$(cd "$HERE/../.." && pwd)
OUT=${GIGA_TEST_OUT:-"$GIGA/../build/host-native/voice_reply"}
CXX=${CXX:-c++}
SAN=();[[ ${1:-} == --sanitize ]] && SAN=(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
mkdir -p "$OUT"
"$CXX" -std=c++17 -fno-exceptions -fno-rtti -Wall -Wextra -Werror -O1 -g "${SAN[@]}" -I"$GIGA/src" \
  -DFIXTURES="\"$GIGA/tests/voice/fixtures\"" "$HERE/test_voice_reply.cpp" \
  "$GIGA/src/voice/giga_voice.cpp" "$GIGA/src/voice/giga_voice_event_decoder.cpp" -o "$OUT/test_voice_reply"
"$OUT/test_voice_reply"
