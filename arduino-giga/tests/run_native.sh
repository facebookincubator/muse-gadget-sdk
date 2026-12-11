#!/bin/bash
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
# Complete host-only gate (Linux/GNU linker and 32-bit runtime required).
# Covers runtime, Link/account/avatar/voice, live call, capture/PDM, setup, touch, storage,
# allocator/logging, pinned dependency reproduction and packaging. Synthetic
# data only; no device, network or real credentials.
#   arduino-giga/tests/run_native.sh [--sanitize]
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
GIGA=$(cd "$HERE/.." && pwd)
ROOT=$(cd "$GIGA/.." && pwd)
OUT=${GIGA_TEST_OUT:-"$ROOT/../build/host-native"}
CXX=${CXX:-c++}
CC=${CC:-cc}
[[ $(uname -s) == Linux ]] || { echo 'The complete gate requires Linux/GNU ld; run portable component suites on other hosts.' >&2; exit 2; }
: "${GIGA_CORE_DIR:?Set GIGA_CORE_DIR to the official Arduino Mbed GIGA 4.6.0 core}"
: "${GIGA_BLE_LIBRARY:?Set GIGA_BLE_LIBRARY to the isolated patched ArduinoBLE}"
: "${GIGA_PDM_LIBRARY:?Set GIGA_PDM_LIBRARY to the isolated PDM including both patches}"
: "${GIGA_BLE_ARCHIVE:?Set GIGA_BLE_ARCHIVE to the official ArduinoBLE 2.1.1 ZIP}"
export GIGA_CORE_DIR GIGA_BLE_LIBRARY GIGA_PDM_LIBRARY GIGA_BLE_ARCHIVE
export GIGA_REQUIRE_M32=1
export CC32=${CC32:-gcc} CXX32=${CXX32:-g++}
SAN=()
[ "${1:-}" = "--sanitize" ] && SAN=(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
mkdir -p "$OUT"

echo "== runtime (GigaMuse, account, avatar sync)"
GIGA_TEST_OUT="$OUT/runtime" bash "$HERE/runtime/run_tests.sh" ${SAN[@]+--sanitize}

echo "== link core (LinkCore + WebSocket, host backend)"
GIGA_TEST_OUT="$OUT/core" bash "$HERE/core/run_host_tests.sh" ${SAN[@]+--sanitize} | tail -1

echo "== voice (push-to-talk notes: SDK contract, threads)"
GIGA_TEST_OUT="$OUT/voice" bash "$HERE/voice/run_tests.sh" ${SAN[@]+--sanitize} | grep -E "tests,|threads:"

echo "== upload backlog (blocked writes, full 20 s note, no-loss/cancel/owner fences)"
GIGA_TEST_OUT="$OUT/upload_backlog" bash "$HERE/upload_backlog/run_tests.sh" ${SAN[@]+--sanitize}

echo "== voice reply correlation / large-envelope regression"
GIGA_TEST_OUT="$OUT/voice_reply" bash "$HERE/voice_reply/run_tests.sh" ${SAN[@]+--sanitize}

echo "== streaming event projection (strict parsing, chunk boundaries, randomized cases)"
GIGA_TEST_OUT="$OUT/event_decoder" bash "$HERE/voice/run_event_tests.sh"

echo "== config (GigaConfig two-slot store)"
STORE=$(mktemp -d)
trap 'rm -rf "$STORE"' EXIT
SDK=(-I"$GIGA/src" -I"$ROOT/esp32/components/muse" -I"$ROOT/esp32/main" -I"$GIGA/third_party/cjson")
"$CC" -std=gnu11 -w -O1 -g ${SAN[@]+"${SAN[@]}"} "${SDK[@]}" -c "$GIGA/third_party/sdk_avatar/avatar_cache.c" -o "$OUT/avatar_cache.o"
"$CXX" -std=c++17 -O1 -g -Wall -Wextra -pthread ${SAN[@]+"${SAN[@]}"} -I"$HERE/config/compat" "${SDK[@]}" \
  -DGIGA_CONFIG_DIRECTORY="\"$STORE\"" -Dfsync=giga_test_fsync \
  "$HERE/config/test_config.cpp" "$GIGA/src/GigaConfig.cpp" "$OUT/avatar_cache.o" -o "$OUT/giga_config_tests"
"$OUT/giga_config_tests"

echo "== storage layout (user partition guards)"
"$CXX" -std=c++17 -O1 -g -Wall -Wextra ${SAN[@]+"${SAN[@]}"} -I"$GIGA/src" "$HERE/test_storage_layout.cpp" \
  -o "$OUT/giga_storage_layout_tests"
"$OUT/giga_storage_layout_tests"

echo "== UI controls (blue Pair and physical green confirmation bounds)"
"$CXX" -std=c++17 -O1 -g -Wall -Wextra ${SAN[@]+"${SAN[@]}"} -I"$GIGA/src" "$HERE/test_ui_logic.cpp" \
  -o "$OUT/giga_ui_logic_tests"
"$OUT/giga_ui_logic_tests"

echo "== live call (CALL/PAIR/HOLD TO TALK, call phases, jack ring and upsampler, H.264 picture path)"
GIGA_TEST_OUT="$OUT/live_call" bash "$HERE/live_call/run_tests.sh" ${SAN[@]+--sanitize}

echo "== caption scrolling (bounds, scrollbar, streaming follow, real input isolation)"
GIGA_TEST_OUT="$OUT/caption_scroll" bash "$HERE/caption_scroll/run_tests.sh" ${SAN[@]+--sanitize}

echo "== audio capture logic / hold / recording UI / FPS / captions"
GIGA_TEST_OUT="$OUT/audio" bash "$HERE/audio/run_tests.sh" ${SAN[@]+--sanitize}

echo "== SDK arena (bounds, alignment, invalid frees and coalescing)"
"$CC" -std=c11 -O1 -g -Wall -Wextra ${SAN[@]+"${SAN[@]}"} -I"$GIGA/src" \
  "$GIGA/src/GigaArena.c" "$HERE/test_arena.c" -o "$OUT/giga_arena_tests"
"$OUT/giga_arena_tests"

echo "== actual external allocator (three-framebuffer SDRAM budget)"
EA="$GIGA_CORE_DIR/libraries/ea_malloc"
# Standard offsetof keeps the vendor's fallback null-pointer idiom out of
# the host sanitizer path; the allocator source and assertions stay intact.
"$CC" -std=gnu11 -include stddef.h -O1 -g ${SAN[@]+"${SAN[@]}"} -I"$EA" \
  "$EA/malloc_freelist.c" "$HERE/test_external_allocator.c" -o "$OUT/giga_external_allocator_tests"
"$OUT/giga_external_allocator_tests"

echo "== non-blocking USB log queue"
"$CXX" -std=c++17 -O1 -g -Wall -Wextra ${SAN[@]+"${SAN[@]}"} -I"$GIGA/src" "$HERE/test_log_lines.cpp" \
  -o "$OUT/giga_log_line_tests"
"$OUT/giga_log_line_tests"

echo "== pairing (event queue, MTU bound, real Link setup core: the GIGA fork)"
P="$ROOT/portable/mg_link_setup"
# The GIGA's own Link setup core (third_party/giga_link_setup, optional Wi-Fi)
# exactly as the firmware builds it (src/shared/sdk_link_setup.c), its header
# FIRST: GigaPairing and the core then share one mgls_* struct layout.
PINC=(-I"$GIGA/third_party/giga_link_setup/include" -I"$P/include" -I"$P/src" -I"$P/src/crypto" -I"$ROOT/protocols")
mkdir -p "$OUT/pairing"
rm -f "$OUT"/pairing/*.o
for f in "$GIGA/src/shared/sdk_link_setup.c" "$GIGA/src/shared/sdk_setup_util.c" "$GIGA/src/shared/sdk_token_proof.c" \
         "$P/src/crypto/mgls_crypto_builtin.c" "$P/src/crypto/mgls_uecc.c"; do
  "$CC" -std=c99 -w -O1 -g ${SAN[@]+"${SAN[@]}"} -DMGLS_RELEASE=1 -DMGLS_ENABLE_LOG=0 "${PINC[@]}" \
    -c "$f" -o "$OUT/pairing/$(basename "$f" .c).o"
done
# The core's RingBuffer.h (reproduced core) and the ring size the isolated
# ArduinoBLE's patched header and tools/build.sh set.
CORE_API="$GIGA_CORE_DIR/cores/arduino"
BLE_HDR="$GIGA_BLE_LIBRARY/src/utility/HCICordioTransport.h"
grep -q "RingBufferN<MG_GIGA_BLE_RX_RING> _rxBuf;" "$BLE_HDR" || { echo "isolated ArduinoBLE header not patched: $BLE_HDR" >&2; exit 1; }
RING=$(sed -nE 's/.*-DMG_GIGA_BLE_RX_RING=([0-9]+).*/\1/p' "$GIGA/tools/build.sh" | head -1)
"$CXX" -std=c++17 -O1 -g -Wall -Wextra ${SAN[@]+"${SAN[@]}"} "${PINC[@]}" -I"$GIGA/src" -I"$CORE_API" \
  -DGIGA_BLE_HEADER_RING="$RING" -DGIGA_TEST_EXPECT_LINK_FORK=1 "$HERE/pairing/test_pairing.cpp" "$OUT"/pairing/*.o -o "$OUT/giga_pairing_tests"
"$OUT/giga_pairing_tests"

echo "== network bootstrap (NTP packet parser, advertising, Wi-Fi validator)"
GIGA_TEST_OUT="$OUT" GIGA_TEST_SANITIZE=$([ ${#SAN[@]} -gt 0 ] && echo 1 || echo 0) bash "$HERE/network/run_tests.sh"

echo "== Link setup fork (optional Wi-Fi provisioning)"
GIGA_TEST_OUT="$OUT/wifi_setup" CC32=${CC32:-gcc} bash "$HERE/wifi_setup/run_tests.sh"

echo "== ArduinoBLE disconnect diagnostics (parser from the patch) + isolated BLE setup"
GIGA_TEST_OUT="$OUT/ble_diag" bash "$HERE/ble_diag/run_tests.sh"

echo "== src/shared units: no symbol defined twice (the firmware's split translation units)"
GIGA_TEST_OUT="$OUT/link_units" bash "$HERE/link_units/run_tests.sh"

echo "== core extractor (synthetic archives)"
PYTHONDONTWRITEBYTECODE=1 python3 "$GIGA/tools/tests/test_setup_core.py" 2>&1 | tail -1

echo "== isolated ADC extractor / secure-stop patch"
PYTHONDONTWRITEBYTECODE=1 python3 "$GIGA/tools/tests/test_setup_adc.py"

echo "== pinned SDK avatar compatibility subset"
PYTHONDONTWRITEBYTECODE=1 python3 "$GIGA/tools/tests/test_sdk_avatar_snapshot.py"

echo "== source package (synthetic exclusion and firmware-vector guards)"
PYTHONDONTWRITEBYTECODE=1 python3 "$GIGA/tools/tests/test_package_source.py"

echo "== shell runner failure/required-coverage negative controls"
PYTHONDONTWRITEBYTECODE=1 python3 "$GIGA/tools/tests/test_runner_gates.py"

echo "== soak criteria (synthetic bounded recovery and failure guards)"
PYTHONDONTWRITEBYTECODE=1 python3 "$GIGA/tools/tests/test_validate_final.py"
