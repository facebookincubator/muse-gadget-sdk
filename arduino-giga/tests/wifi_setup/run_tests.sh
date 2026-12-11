#!/bin/bash
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
# Real GIGA Link setup fork tests, including GNU-linker fault injection.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
GIGA=$(cd "$HERE/../.." && pwd)
ROOT=$(cd "$GIGA/.." && pwd)
OUT=${GIGA_TEST_OUT:-"$ROOT/../build/host-native/wifi_setup"}
CC=${CC:-cc}
M32_CC=${CC32:-$CC}
M32_AVAILABLE=1
mkdir -p "$OUT"
if ! printf '%s\n' 'int main(void) { return 0; }' | "$M32_CC" -x c -std=c11 -m32 -o "$OUT/probe_m32" - 2>"$OUT/probe_m32.log"; then
  M32_AVAILABLE=0
  if [[ ${GIGA_REQUIRE_M32:-0} == 1 ]]; then
    echo 'Required 32-bit C toolchain is unavailable (set CC32).' >&2
    exit 1
  fi
  echo 'NOT RUN (m32): toolchain probe failed; this is a partial gate.' >&2
fi
P="$ROOT/portable/mg_link_setup"
INC=(-I"$GIGA/third_party/giga_link_setup/include" -I"$P/include" -I"$P/src" -I"$P/src/crypto" -I"$ROOT/protocols")
STRICT=(-std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion -Wcast-qual
  -Wstrict-prototypes -Wmissing-prototypes -Werror)
SRC=("$GIGA/src/shared/sdk_link_setup.c" "$GIGA/src/shared/sdk_setup_util.c" "$GIGA/src/shared/sdk_token_proof.c" "$P/src/crypto/mgls_crypto_builtin.c" "$P/src/crypto/mgls_uecc.c")
echo '== strict release build of the fork (both include orders)'
"$CC" "${STRICT[@]}" "${INC[@]}" -DMGLS_RELEASE=1 -DMGLS_ENABLE_LOG=0 -Os -c "$GIGA/src/shared/sdk_link_setup.c" -o "$OUT/release.o"
"$CC" "${STRICT[@]}" -I"$P/include" -I"$P/src" -I"$P/src/crypto" -I"$ROOT/protocols" \
  -I"$GIGA/third_party/giga_link_setup/include" -DMGLS_RELEASE=1 -DMGLS_ENABLE_LOG=0 -Os \
  -c "$GIGA/src/shared/sdk_link_setup.c" -o "$OUT/release_reversed.o"
WRAP=(-DGIGA_TEST_WRAP_DERIVE=1 -Wl,--wrap=mgtp_derive_key)
for build in plain san m32 fault fault_san fault_m32; do
  BCC=$CC
  case $build in
    plain) FL=(-O2 -g) ;;
    san) FL=(-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer) ;;
    m32) [[ $M32_AVAILABLE == 1 ]] || continue; BCC=$M32_CC; FL=(-m32 -O2) ;;
    fault) FL=(-O2 -g "${WRAP[@]}") ;;
    fault_san) FL=(-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer "${WRAP[@]}") ;;
    fault_m32) [[ $M32_AVAILABLE == 1 ]] || continue; BCC=$M32_CC; FL=(-m32 -O2 "${WRAP[@]}") ;;
  esac
  echo "== tests ($build)"
  if ! "$BCC" -std=c11 -Wall -Wextra -Werror "${FL[@]}" "${INC[@]}" -DMGLS_RELEASE=1 \
      "$HERE/test_wifi_setup.c" "${SRC[@]}" -o "$OUT/test_wifi_setup_$build" 2>"$OUT/build_$build.log"; then
    cat "$OUT/build_$build.log" >&2
    exit 1
  fi
  "$OUT/test_wifi_setup_$build" | tail -1
done
