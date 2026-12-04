#!/bin/bash
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
# Host tests of the ArduinoBLE disconnect diagnostics: arduino-giga/tests/ble_diag/run_tests.sh
# The parser header is taken from the patch itself, so the test covers exactly what the patch adds.
# Then tools/tests/test_setup_ble.py (set GIGA_BLE_ARCHIVE to the official zip to include it).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
GIGA=$(cd "$HERE/../.." && pwd)
OUT=${GIGA_TEST_OUT:-"$GIGA/../build/host-native/ble_diag"}
CXX=${CXX:-c++}
: "${GIGA_BLE_ARCHIVE:?Set GIGA_BLE_ARCHIVE to the official ArduinoBLE 2.1.1 ZIP; the reproduction gate must not skip}"
mkdir -p "$OUT/include"
PATCH="$GIGA/patches/arduinoble-2.1.1-disconnect-diagnostics.patch"
# The new file's hunk: every '+' line after '+++ b/src/utility/HCIDisconnectDiag.h'.
awk '/^\+\+\+ b\/src\/utility\/HCIDisconnectDiag.h/{on=1;next} on&&/^--- /{on=0} on&&/^@@/{next} on&&/^\+/{print substr($0,2)}' \
	"$PATCH" > "$OUT/include/HCIDisconnectDiag.h"
grep -q "hciParseDisconnComplete" "$OUT/include/HCIDisconnectDiag.h"
for build in plain san; do
	case $build in
	plain) FL=(-O2) ;;
	san) FL=(-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all) ;;
	esac
	"$CXX" -std=gnu++14 -Wall -Wextra -Werror "${FL[@]}" -I"$OUT/include" "$HERE/test_hci_disconnect_diag.cpp" -o "$OUT/test_$build"
	printf 'parser (%s): ' "$build"
    "$OUT/test_$build" | tail -1
done
python3 "$GIGA/tools/tests/test_setup_ble.py" -q
