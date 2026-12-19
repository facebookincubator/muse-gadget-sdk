#!/bin/bash
# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# Host checks for components/aitoy_storage's portable cores (docs/storage.md), the SD task's request slot,
# the last NFC card across an owner change, and the eyes UI's face hook the card's faces use.
#
#   CC                     the compiler (default cc)
#   AIT_SAN=0              no ASan/UBSan (they're on where they run here: a probe is built and run first, and a
#                          sanitizer that can't run says so and the checks run without it)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cc=${CC:-cc}
san="-fsanitize=address,undefined -fno-omit-frame-pointer"
if [ "${AIT_SAN:-1}" = 0 ]; then
	san=""
elif ! echo 'int main(void){return 0;}' | $cc $san -x c - -o "$out/.san" 2>/dev/null; then
	echo "sanitizers: skipped ($cc doesn't build with them)"
	san=""
elif "$out/.san" >/dev/null 2>&1; then
	:
else
	echo "sanitizers: skipped (their runtime doesn't run here: the probe exited $?)"
	san=""
fi
# shellcheck disable=SC2086
$cc -std=c11 -O1 -g -Wall -Wextra -Werror $san -D_POSIX_C_SOURCE=200809L \
	-I"$here/../core" -I"$here" \
	"$here/test_storage.c" "$here/sim_rc522.c" \
	"$here/../core/ait_ndef.c" "$here/../core/ait_rc522.c" "$here/../core/ait_msc.c" "$here/../core/ait_text.c" \
	"$here/../core/ait_jpeg.c" "$here/../core/ait_avi.c" \
	-o "$out/test_storage"
"$out/test_storage"

# the SD task's request slot (ait_sd.c), its task on a host thread over host stand-ins for the SDK (stub/); then a
# boot with another owner's card, with a set that can't be read, and a change while the storage starts
# shellcheck disable=SC2086
$cc -std=c11 -O1 -g -Wall -Wextra -Werror $san -D_POSIX_C_SOURCE=200809L -pthread \
	-I"$here/stub" -I"$here/../include" -I"$here/../core" -I"$here/.." -I"$here/../../muse_gadget/include" \
	"$here/test_sd.c" -o "$out/test_sd"
"$out/test_sd"
"$out/test_sd" owed
"$out/test_sd" unknown
"$out/test_sd" race

# the last NFC card across an owner change: ait_nfc.c on the core's MFRC522 simulation (test_nfc.c)
# shellcheck disable=SC2086
$cc -std=c11 -O1 -g -Wall -Wextra -Werror $san -D_POSIX_C_SOURCE=200809L \
	-I"$here/stub" -I"$here/../include" -I"$here/../core" -I"$here/.." -I"$here" -I"$here/../../aitoy_ui/include" \
	-I"$here/../../muse_gadget/include" "$here/test_nfc.c" "$here/sim_rc522.c" "$here/../core/ait_ndef.c" \
	"$here/../core/ait_rc522.c" "$here/../core/ait_text.c" -o "$out/test_nfc"
"$out/test_nfc"

# `eyes?` across an owner change: ait_eyes.c (included whole) on the still path (test_eyes.c)
# shellcheck disable=SC2086
$cc -std=c11 -O1 -g -Wall -Wextra -Werror $san -D_POSIX_C_SOURCE=200809L \
	-I"$here/stub_eyes" -I"$here/stub" -I"$here/../include" -I"$here/../core" -I"$here/.." \
	-I"$here/../../aitoy_ui/include" -I"$here/../../muse_gadget/include" "$here/test_eyes.c" \
	"$here/../core/ait_jpeg.c" "$here/../core/ait_avi.c" -o "$out/test_eyes"
"$out/test_eyes"

# the eyes UI's face hook, on aitoy_ui's own scene code (plain and byte-swapped builds)
ui=$here/../../aitoy_ui
ui_srcs=()
for f in "$ui"/ait_*.c; do
	case $f in
	*keys*) ;;
	*) ui_srcs+=("$f") ;;
	esac
done
for swap in "" -DAIT_FB_SWAP; do
	# shellcheck disable=SC2086
	$cc -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-missing-field-initializers $san -D_POSIX_C_SOURCE=200809L $swap \
		-I"$ui" -I"$ui/include" "$here/test_face.c" "${ui_srcs[@]}" -o "$out/test_face" -lm
	"$out/test_face"
done
