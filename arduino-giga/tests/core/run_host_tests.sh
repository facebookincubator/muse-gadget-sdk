#!/bin/bash
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
# LinkCore + WebSocket tests on a host without OpenSSL 3 (macOS), with
# host_backend.cpp (portable builtin SHA/HMAC/HKDF/AES-GCM, stand-in X25519).
# The RFC 7748 / cacophony vector tests need the OpenSSL build (CMakeLists.txt).
#   arduino-giga/tests/core/run_host_tests.sh [--sanitize] [filter]
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
GIGA=$(cd "$HERE/../.." && pwd)
ROOT=$(cd "$GIGA/.." && pwd)
OUT=${GIGA_TEST_OUT:-"$ROOT/../build/host-native/core"}
CXX=${CXX:-c++}
CC=${CC:-cc}
SAN=()
if [ "${1:-}" = "--sanitize" ]; then SAN=(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer); shift; fi
mkdir -p "$OUT"
NC="$ROOT/esp32/components/noise_core"
P="$ROOT/portable/mg_link_setup"
for f in mgls_crypto_builtin mgls_uecc; do
  "$CC" -std=c99 -w -O1 -g ${SAN[@]+"${SAN[@]}"} -I"$GIGA/third_party/giga_link_setup/include" -I"$P/include" -I"$P/src" -I"$P/src/crypto" -c "$P/src/crypto/$f.c" -o "$OUT/$f.o"
done
"$CC" -std=c99 -w -O1 -g ${SAN[@]+"${SAN[@]}"} -I"$GIGA/third_party/giga_link_setup/include" -I"$P/include" -I"$P/src" -I"$P/src/crypto" -I"$ROOT/protocols" -c "$P/src/mgls_util.c" -o "$OUT/mgls_util.o"
for f in ClientSession InitiatorHandshake ServiceCodec Status Transport TransportFrameCodec; do
  "$CXX" -std=c++17 -fno-exceptions -fno-rtti -w -O1 -g ${SAN[@]+"${SAN[@]}"} -isystem "$NC/include" -c "$NC/src/$f.cpp" -o "$OUT/nc_$f.o"
done
STRICT=(-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Wold-style-cast -Werror)
for f in core/giga_ws core/giga_link voice/giga_voice voice/giga_voice_event_decoder voice/giga_voice_link_transport; do
  "$CXX" -std=c++17 -fno-exceptions -fno-rtti -O1 -g ${SAN[@]+"${SAN[@]}"} "${STRICT[@]}" -isystem "$NC/include" \
    -I"$GIGA/src/core" -c "$GIGA/src/$f.cpp" -o "$OUT/giga_$(basename "$f").o"
done
for f in test_main test_support test_ws test_link test_voice_link host_backend; do
  "$CXX" -std=c++17 -fno-exceptions -fno-rtti -O1 -g -Wall -Wextra -Werror ${SAN[@]+"${SAN[@]}"} -isystem "$NC/include" \
    -I"$GIGA/src/core" -I"$GIGA/src" -I"$HERE" -I"$GIGA/third_party/giga_link_setup/include" -I"$P/include" -I"$P/src/crypto" -c "$HERE/$f.cpp" -o "$OUT/t_$f.o"
done
"$CXX" ${SAN[@]+"${SAN[@]}"} "$OUT"/t_*.o "$OUT"/giga_*.o "$OUT"/nc_*.o "$OUT"/mgls_*.o -o "$OUT/giga_link_core_host_tests"
"$OUT/giga_link_core_host_tests" "$@"
