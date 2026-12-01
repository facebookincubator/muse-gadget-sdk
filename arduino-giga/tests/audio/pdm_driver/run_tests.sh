#!/bin/bash
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
# The REAL patched GIGA PDM driver (the isolated library from tools/setup_pdm.py:
# PDM.cpp + audio.c + PDMDoubleBuffer.cpp) on a recording STM32H7 HAL stub,
# and its buffer path against synthetic indexed samples. No microphone.
#   GIGA_PDM_LIBRARY=<setup_pdm.py output>/PDM tests/audio/pdm_driver/run_tests.sh [--sanitize] [--m32]
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
LIB=${GIGA_PDM_LIBRARY:?Set GIGA_PDM_LIBRARY to the isolated PDM from tools/setup_pdm.py}
P="$LIB/src"
grep -q "g_pdm_diag" "$P/STM32H747_dfsdm/audio.c" || { echo "GIGA_PDM_LIBRARY is not the patched copy" >&2; exit 2; }
OUT=${GIGA_TEST_OUT:-"$HERE/../../../../build/host-native/pdm_driver"}
CC=${CC:-cc}; CXX=${CXX:-c++}
SAN=(); M32=()
for a in "$@"; do
  case "$a" in
    --sanitize) SAN=(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer) ;;
    --m32) M32=(-m32) ;;
  esac
done
mkdir -p "$OUT"
H="$HERE/halstub"
DEFS=(-DARDUINO_GIGA -DCORE_CM7)
"$CC" -std=c11 -O1 -g -w ${M32[@]+"${M32[@]}"} ${SAN[@]+"${SAN[@]}"} -I"$H" -include "$H/realloc_hook.h" "${DEFS[@]}" \
  -c "$P/STM32H747_dfsdm/audio.c" -o "$OUT/audio.o"
"$CXX" -std=c++17 -O1 -g -w ${M32[@]+"${M32[@]}"} ${SAN[@]+"${SAN[@]}"} -I"$H" -I"$P" -include "$H/realloc_hook.h" "${DEFS[@]}" \
  -c "$P/STM32H747_dfsdm/PDM.cpp" -o "$OUT/PDM.o"
"$CXX" -std=c++17 -O1 -g -w ${M32[@]+"${M32[@]}"} ${SAN[@]+"${SAN[@]}"} -I"$H" -I"$P" -include "$H/realloc_hook.h" \
  -c "$P/utility/PDMDoubleBuffer.cpp" -o "$OUT/dbuf_hooked.o"
"$CXX" -std=c++17 -O1 -g -Wall ${M32[@]+"${M32[@]}"} ${SAN[@]+"${SAN[@]}"} -I"$H" -I"$P" -I"$P/STM32H747_dfsdm" "${DEFS[@]}" \
  "$HERE/test_pdm_driver.cpp" "$HERE/stubs_time.cpp" "$OUT/PDM.o" "$OUT/audio.o" "$OUT/dbuf_hooked.o" -o "$OUT/giga_pdm_driver_tests"
"$OUT/giga_pdm_driver_tests" | tail -1
"$CXX" -std=c++17 -O1 -g -Wall ${M32[@]+"${M32[@]}"} ${SAN[@]+"${SAN[@]}"} -I"$H" -I"$P" \
  "$HERE/test_pdm_buffers.cpp" "$P/utility/PDMDoubleBuffer.cpp" -o "$OUT/giga_pdm_buffer_tests"
LSAN_OPTIONS="suppressions=$HERE/lsan.supp:print_suppressions=0" "$OUT/giga_pdm_buffer_tests" | tail -1
