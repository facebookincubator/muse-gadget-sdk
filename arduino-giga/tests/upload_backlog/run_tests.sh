#!/bin/bash
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
# Scripted upload-backpressure / complete-note buffering tests. No device or network.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
GIGA=$(cd "$HERE/../.." && pwd)
OUT=${GIGA_TEST_OUT:-"$GIGA/../build/host-native/upload_backlog"}
CXX=${CXX:-c++}
SAN=();[[ ${1:-} == --sanitize ]] && SAN=(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
mkdir -p "$OUT"
"$CXX" -std=c++17 -fno-exceptions -fno-rtti -Wall -Wextra -Werror -O1 -g "${SAN[@]}" -DHAVE_UPLOAD_METRICS -I"$GIGA/src" \
  "$HERE/test_upload_backlog.cpp" "$GIGA/src/voice/giga_voice.cpp" "$GIGA/src/voice/giga_voice_event_decoder.cpp" \
  -lpthread -o "$OUT/test_upload_backlog"
"$OUT/test_upload_backlog"
if [[ ${1:-} == --sanitize ]]; then
  "$CXX" -std=c++17 -fno-exceptions -fno-rtti -Wall -Wextra -Werror -O1 -g -fsanitize=thread -DHAVE_UPLOAD_METRICS -I"$GIGA/src" \
    "$HERE/test_upload_backlog.cpp" "$GIGA/src/voice/giga_voice.cpp" "$GIGA/src/voice/giga_voice_event_decoder.cpp" \
    -lpthread -o "$OUT/test_upload_backlog_tsan"
  "$OUT/test_upload_backlog_tsan"
fi
