#!/bin/bash
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
# Host build + run of the portable GIGA runtime tests (no network, no device).
#   arduino-giga/tests/runtime/run_tests.sh [--sanitize] [--m32]
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
GIGA=$(cd "$HERE/../.." && pwd)
ROOT=$(cd "$GIGA/.." && pwd)
OUT=${GIGA_TEST_OUT:-"$ROOT/../build/host-runtime"}
CXX=${CXX:-c++}
CC=${CC:-cc}
FLAGS=()
for a in "$@"; do
  case "$a" in
    --sanitize) FLAGS+=(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer) ;;
    --m32) FLAGS+=(-m32) ;;
    *) echo "unknown option $a" >&2; exit 2 ;;
  esac
done
mkdir -p "$OUT"
INC=(-I"$GIGA/src" -I"$GIGA/src/core" -I"$GIGA/src/account" -I"$GIGA/third_party/cjson"
     -isystem "$ROOT/esp32/components/noise_core/include")
STRICT=(-std=c++17 -fno-exceptions -fno-rtti -Wall -Wextra -Wpedantic -Wshadow -Wconversion
        -Wsign-conversion -Wold-style-cast -Wnon-virtual-dtor -Werror)
"$CC" -std=c99 -O1 -g ${FLAGS[@]+"${FLAGS[@]}"} -c "$GIGA/third_party/cjson/cJSON.c" -o "$OUT/cJSON.o"
for f in account/giga_account_json account/giga_vm_api account/giga_credentials account/giga_register; do
  "$CXX" "${STRICT[@]}" -O1 -g ${FLAGS[@]+"${FLAGS[@]}"} "${INC[@]}" -c "$GIGA/src/$f.cpp" -o "$OUT/$(basename "$f").o"
done
"$CXX" "${STRICT[@]}" -O1 -g ${FLAGS[@]+"${FLAGS[@]}"} "${INC[@]}" -c "$GIGA/src/GigaMuse.cpp" -o "$OUT/GigaMuse.o"
# The avatar module as the firmware builds it: its wrappers compile the SDK's
# avatar_webp.c, main's identity parser, the matte and libwebp unmodified.
mkdir -p "$OUT/avatar"
rm -f "$OUT"/avatar/*.o
WEBP=(-I"$GIGA/third_party/libwebp" -I"$GIGA/third_party/libwebp/src" -I"$GIGA/third_party/cjson")
for c in "$GIGA"/src/avatar/giga_avatar_alloc.c "$GIGA"/src/avatar/shared/*.c "$GIGA"/src/avatar/shared/webp/*.c; do
  "$CC" -std=c11 -O1 -g -w ${FLAGS[@]+"${FLAGS[@]}"} "${WEBP[@]}" -c "$c" -o "$OUT/avatar/$(basename "$c" .c).o"
done
"$CXX" "${STRICT[@]}" -O1 -g ${FLAGS[@]+"${FLAGS[@]}"} "${INC[@]}" -c "$GIGA/src/avatar/giga_avatar_client.cpp" -o "$OUT/avatar/giga_avatar_client.o"
# Independent counts for the device's root bundle (Python's own PEM decoder).
read ROOTS ROOTS_DER < <(python3 - "$GIGA/third_party/tls/cacert.pem" "$GIGA/src/GigaTrustRoots.h" <<'PY'
import re, ssl, sys
text = open(sys.argv[2]).read()
blocks = re.findall(r"-----BEGIN CERTIFICATE-----.*?-----END CERTIFICATE-----", text, re.S)
print(len(blocks), sum(len(ssl.PEM_cert_to_DER_cert(b)) for b in blocks))
PY
)
"$CXX" -std=c++17 -fno-exceptions -fno-rtti -Wall -Wextra -Werror -O1 -g ${FLAGS[@]+"${FLAGS[@]}"} "${INC[@]}" \
  -DGIGA_TEST_ROOTS="$ROOTS" -DGIGA_TEST_ROOTS_DER_BYTES="$ROOTS_DER" \
  -DGIGA_TEST_FIXTURES="\"$GIGA/tests/avatar/fixtures\"" -c "$HERE/test_runtime.cpp" -o "$OUT/test_runtime.o"
"$CXX" ${FLAGS[@]+"${FLAGS[@]}"} "$OUT"/test_runtime.o "$OUT"/GigaMuse.o "$OUT"/giga_*.o "$OUT"/avatar/*.o "$OUT"/cJSON.o -o "$OUT/giga_runtime_tests"
"$OUT/giga_runtime_tests"

# LinkCore + noise_core (unmodified) with the worker's latched clock.
NC="$ROOT/esp32/components/noise_core"
mkdir -p "$OUT/link"
for f in ClientSession InitiatorHandshake ServiceCodec Status Transport TransportFrameCodec; do
  "$CXX" -std=c++17 -fno-exceptions -fno-rtti -w -O1 -g ${FLAGS[@]+"${FLAGS[@]}"} -isystem "$NC/include" \
    -c "$NC/src/$f.cpp" -o "$OUT/link/nc_$f.o"
done
for f in giga_ws giga_link; do
  "$CXX" "${STRICT[@]}" -O1 -g ${FLAGS[@]+"${FLAGS[@]}"} "${INC[@]}" -c "$GIGA/src/core/$f.cpp" -o "$OUT/link/$f.o"
done
"$CXX" -std=c++17 -fno-exceptions -fno-rtti -Wall -Wextra -Werror -O1 -g ${FLAGS[@]+"${FLAGS[@]}"} "${INC[@]}" \
  "$HERE/test_link_clock.cpp" "$OUT"/link/*.o "$OUT"/GigaMuse.o "$OUT"/giga_*.o "$OUT"/avatar/*.o "$OUT"/cJSON.o \
  -o "$OUT/giga_link_clock_tests"
"$OUT/giga_link_clock_tests"
