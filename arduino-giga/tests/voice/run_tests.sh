#!/bin/bash
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
# Voice-note client tests (host): arduino-giga/tests/voice/run_tests.sh [--sanitize]
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
GIGA=$(cd "$HERE/../.." && pwd)
ROOT=$(cd "$GIGA/.." && pwd)
OUT=${GIGA_TEST_OUT:-"$ROOT/../build/host-native/voice"}
CXX=${CXX:-c++}
SAN=()
if [ "${1:-}" = "--sanitize" ]; then SAN=(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer); fi
mkdir -p "$OUT"
STRICT=(-std=c++17 -fno-exceptions -fno-rtti -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Werror)
"$CXX" "${STRICT[@]}" -O1 -g ${SAN[@]+"${SAN[@]}"} -c "$GIGA/src/voice/giga_voice.cpp" -o "$OUT/giga_voice.o"
"$CXX" "${STRICT[@]}" -O1 -g ${SAN[@]+"${SAN[@]}"} -c "$GIGA/src/voice/giga_voice_event_decoder.cpp" -o "$OUT/giga_voice_event_decoder.o"
"$CXX" -std=c++17 -fno-exceptions -fno-rtti -Wall -Wextra -Werror -O1 -g ${SAN[@]+"${SAN[@]}"} -I"$GIGA/src" \
  -I"$ROOT/esp32/components/muse" -c "$HERE/test_voice.cpp" -o "$OUT/test_voice.o"
"$CXX" ${SAN[@]+"${SAN[@]}"} "$OUT/test_voice.o" "$OUT/giga_voice.o" "$OUT/giga_voice_event_decoder.o" -o "$OUT/giga_voice_tests"
"$OUT/giga_voice_tests"

# Threads: capture thread + canceller + worker, under ThreadSanitizer (and ASan above).
"$CXX" -std=c++17 -fno-exceptions -fno-rtti -Wall -Wextra -Werror -O1 -g ${SAN[@]+"${SAN[@]}"} -I"$GIGA/src" \
  "$HERE/test_voice_threads.cpp" "$GIGA/src/voice/giga_voice.cpp" "$GIGA/src/voice/giga_voice_event_decoder.cpp" -o "$OUT/giga_voice_thread_tests" -lpthread
"$OUT/giga_voice_thread_tests"
if [ ${#SAN[@]} -gt 0 ]; then
  "$CXX" -std=c++17 -fno-exceptions -fno-rtti -Wall -Wextra -Werror -O1 -g -fsanitize=thread -I"$GIGA/src" \
    "$HERE/test_voice_threads.cpp" "$GIGA/src/voice/giga_voice.cpp" "$GIGA/src/voice/giga_voice_event_decoder.cpp" -o "$OUT/giga_voice_thread_tests_tsan" -lpthread
  "$OUT/giga_voice_thread_tests_tsan"
fi
