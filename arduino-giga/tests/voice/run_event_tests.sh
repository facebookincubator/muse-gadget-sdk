#!/bin/bash
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
# Strict, synthetic tests of the streaming event decoder. No device/network.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
OUT=${GIGA_TEST_OUT:-"$ROOT/../build/event_decoder"}
CXX=${CXX:-c++}
M32_CXX=${CXX32:-$CXX}
M32_AVAILABLE=1
mkdir -p "$OUT"
# A source regression must not masquerade as an unavailable toolchain.
if ! printf '%s\n' 'int main() { return 0; }' | "$M32_CXX" -x c++ -std=c++17 -m32 -o "$OUT/probe_m32" - 2>"$OUT/probe_m32.log"; then
  M32_AVAILABLE=0
  if [[ ${GIGA_REQUIRE_M32:-0} == 1 ]]; then
    echo 'Required 32-bit C++ toolchain is unavailable (set CXX32).' >&2
    exit 1
  fi
  echo 'NOT RUN (m32): toolchain probe failed; this is a partial gate.' >&2
fi
SRC="$ROOT/src/voice/giga_voice_event_decoder.cpp"
STRICT=(-std=c++17 -fno-exceptions -fno-rtti -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Werror)
echo '== strict build of the decoder'
"$CXX" "${STRICT[@]}" -O2 -c "$SRC" -o "$OUT/decoder.o"
for build in plain san m32; do
  BXX=$CXX
  case $build in
    plain) FL=(-O2) ;;
    san) FL=(-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer) ;;
    m32) [[ $M32_AVAILABLE == 1 ]] || continue; BXX=$M32_CXX; FL=(-m32 -O2) ;;
  esac
  if ! "$BXX" -std=c++17 -Wall -Wextra -Werror "${FL[@]}" -I"$ROOT/src/voice" "$HERE/test_event_decoder.cpp" "$SRC" \
      -o "$OUT/decoder_$build" 2>"$OUT/build_$build.log" ||
      ! "$BXX" -std=c++17 -Wall -Wextra -Werror "${FL[@]}" -I"$ROOT/src/voice" "$HERE/test_event_random.cpp" "$SRC" \
      -o "$OUT/random_$build" 2>>"$OUT/build_$build.log"; then
    cat "$OUT/build_$build.log" >&2
    exit 1
  fi
  printf 'fixtures/adversarial (%s): ' "$build"
  "$OUT/decoder_$build" "$HERE/fixtures" | tail -1
  printf 'differential/corruption (%s): ' "$build"
  "$OUT/random_$build" | tail -1
done
