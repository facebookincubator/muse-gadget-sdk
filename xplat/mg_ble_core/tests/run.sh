#!/usr/bin/env bash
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
#
# The core builds with nothing but its port: every source but mg_opus.c
# (esp32/tests/test_mg_codecs builds it with libopus), with the host port
# (tests/host/mg_port.h) and no platform headers, -Werror, in the default build
# and in one with LC3, its 24 kHz rate, Opus and a BLE-only gadget; without a
# port, mg_config.h and mg_voice.h build only with MG_NO_PORT. The behavior
# tests run the same sources in esp32/tests (test_mg_ble, test_mg_session,
# test_mg_play, test_mg_smp and the rest).
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
REPO="$(cd "$ROOT/../.." && pwd)"
B="$HERE/build"
CC="${CC:-cc}"
mkdir -p "$B"
cd "$ROOT"

INC=(-I"$HERE/host" -Iinclude -Isrc -Ismp -I"$REPO/protocols" -I"$REPO/xplat/libsbc/include"
	-I"$REPO/xplat/liblc3/include" -I"$REPO/xplat/mg_device_session/include" -I"$REPO/xplat/muse_vstream/include")
STRICT=(-std=gnu11 -Wall -Wextra -Werror)
# mg_opus.c needs libopus's CELT headers: esp32/tests/test_mg_codecs builds it.
SRCS=($(ls src/*.c smp/*.c | grep -v 'src/mg_opus.c'))

step() { printf '\n== %s\n' "$*"; }

for cfg in "default:" "lc3, 24 kHz, opus, BLE only:-DCONFIG_MUSE_GADGET_BLE_LC3=1 -DCONFIG_MUSE_GADGET_BLE_LC3_24K=1 -DCONFIG_MUSE_GADGET_BLE_OPUS=1 -DCONFIG_MUSE_GADGET_BLE_STANDALONE=1"; do
	name="${cfg%%:*}"
	read -r -a defs <<< "${cfg#*:}"
	step "every source but mg_opus.c builds with the host port ($name)"
	for f in "${SRCS[@]}"; do
		"$CC" "${STRICT[@]}" ${defs[@]+"${defs[@]}"} "${INC[@]}" -c "$f" -o "$B/$(basename "$f" .c).o"
	done
	echo "  ok: ${#SRCS[@]} files"
done

step "no platform header in the core"
if grep -n -E '#include *[<"](esp_|freertos/|sdkconfig|zephyr/|nimble/|host/ble_)' src/*.[ch] include/*.h smp/*.[ch]; then
	echo "the core includes a platform header: it goes in the port (README.md, Porting)" >&2
	exit 1
fi
echo "  ok"

step "no port: an #error, unless the build says so (MG_NO_PORT)"
for h in mg_config.h mg_voice.h; do
	if echo "#include \"$h\"" | "$CC" "${STRICT[@]}" -Iinclude -Isrc -fsyntax-only -x c - 2>/dev/null; then
		echo "$h builds with no port and no MG_NO_PORT" >&2
		exit 1
	fi
	echo "#include \"$h\"" | "$CC" "${STRICT[@]}" -DMG_NO_PORT -Iinclude -Isrc -fsyntax-only -x c -
done
echo "  ok"
