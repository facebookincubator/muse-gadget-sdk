#!/bin/bash
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
GIGA=$(cd "$HERE/../.." && pwd)
OUT=${GIGA_TEST_OUT:-"$GIGA/../../build/host-native/audio"}
mkdir -p "$OUT"
SAN=()
[ "${1:-}" = "--sanitize" ] && SAN=(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
"${CXX:-c++}" -std=c++17 -O1 -g -Wall -Wextra ${SAN[@]+"${SAN[@]}"} -I"$GIGA/src" \
    "$HERE/test_audio_logic.cpp" -o "$OUT/giga_audio_logic_tests"
"$OUT/giga_audio_logic_tests"
ROOT=$(cd "$GIGA/.." && pwd)
"${CXX:-c++}" -std=c++17 -O1 -g -Wall -Wextra -pthread ${SAN[@]+"${SAN[@]}"} \
    -I"$HERE/compat" -I"$GIGA/src" -I"$ROOT/esp32/components/noise_core/include" \
    -I"$ROOT/esp32/components/muse" -I"$ROOT/esp32/main" -I"$ROOT/protocols" \
    -DCONFIG_GIGA_MIC_JACK=1 "$HERE/test_capture_worker.cpp" "$GIGA/src/GigaCapture.cpp" "$GIGA/src/GigaCaptureSink.cpp" -o "$OUT/giga_capture_worker_tests"
"$OUT/giga_capture_worker_tests"
# The default microphone: the shield PDM capture worker against the PDM stand-in.
"${CXX:-c++}" -std=c++17 -O1 -g -Wall -Wextra -pthread ${SAN[@]+"${SAN[@]}"} \
    -I"$HERE/compat" -I"$GIGA/src" -I"$ROOT/esp32/components/noise_core/include" \
    -I"$ROOT/esp32/components/muse" -I"$ROOT/esp32/main" -I"$ROOT/protocols" \
    -DCONFIG_GIGA_MIC_JACK=0 "$HERE/test_pdm_capture_worker.cpp" "$GIGA/src/GigaCapturePdm.cpp" "$GIGA/src/GigaCaptureSink.cpp" -o "$OUT/giga_pdm_capture_worker_tests"
"$OUT/giga_pdm_capture_worker_tests"
# The mock's flags API matches Mbed's (a numeric second argument is "clear").
"${CXX:-c++}" -std=c++17 -O1 -g -Wall -Wextra -pthread ${SAN[@]+"${SAN[@]}"} -I"$HERE/compat" \
    "$HERE/test_mbed_flags.cpp" -o "$OUT/giga_mbed_flags_tests"
"$OUT/giga_mbed_flags_tests"
# The real patched PDM driver is a required part of this audio gate.
: "${GIGA_PDM_LIBRARY:?Set GIGA_PDM_LIBRARY to the tools/setup_pdm.py output; PDM driver coverage is required}"
GIGA_TEST_OUT="$OUT/pdm_driver" bash "$HERE/pdm_driver/run_tests.sh" ${SAN[@]+--sanitize}
