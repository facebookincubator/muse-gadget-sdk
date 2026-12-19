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

# Host checks for the command path core: envelopes and control messages against the protocol's reference bytes, and
# cJSON's number printing with the board's printf.
# Needs a C compiler and cJSON (tools/host_deps.sh).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=../../../tools/host_deps.sh
. "$here/../../../tools/host_deps.sh"
host_san
host_cjson
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
python3 "$here/gen_vectors.py" "$out/vectors.h"
# shellcheck disable=SC2086
cc -std=gnu99 -O1 -g $SAN -Wall -Wextra -Werror -Wno-unused-parameter -DCONFIG_CJSON_USE=1 -I"$here/shim" -I"$here/../core" \
	-I"$CJSON_DIR" -I"$out" "$here/test_mgc.c" "$here/../core/mgc_core.c" "$here/../core/mgc_wire.c" "$CJSON_DIR/cJSON.c" -lm \
	-o "$out/t"
"$out/t" "$@"
repo=$(cd "$here/../../../.." && pwd)
ble=$repo/esp32/components/muse_gadget_ble
# shellcheck disable=SC2086
cc -std=gnu99 -O1 -g $SAN -Wall -Wextra -Werror -Wno-unused-parameter -DCONFIG_CJSON_USE=1 -I"$here/stub" -I"$here/shim" \
	-I"$here/../include" -I"$here/../core" \
	-I"$here/../../muse_gadget/include" -I"$here/../../muse_gadget" -I"$here/../../muse_gadget/compat" \
	-I"$here/../../mg_wifi/include" -I"$here/../../mg_wifi/core" -I"$ble" -I"$ble/include" -I"$ble/smp" \
	-I"$ble/haptics" -I"$ble/seal" -I"$repo/esp32/components/muse_vstream/include" -I"$repo/xplat/mg_device_session/include" \
	-I"$repo/xplat/mg_link_setup/include" -I"$repo/xplat/mg_link_setup/src" -I"$repo/xplat/libsbc/include" \
	-I"$repo/xplat/lc3fx/include" -I"$repo/protocols" -I"$CJSON_DIR" \
	"$here/test_cmd_bk.c" "$here/../core/mgc_core.c" "$here/../core/mgc_wire.c" "$CJSON_DIR/cJSON.c" -lm -o "$out/bk"
"$out/bk"
# cJSON's number printing as the board builds it: the SDK's cJSON with sprintf bounded, and the SDK's printf wrapped in
sdk=${BEKEN_SDK_ROOT:-$HOME/beken-sdk}/bk_avdk_smp/ap
if [ -f "$sdk/middleware/driver/uart/printf.c" ] && [ -f "$sdk/components/json/cJSON.c" ]; then
	# shellcheck disable=SC2086
	cc -std=gnu99 -O1 -g $SAN -w -U_FORTIFY_SOURCE -DCONFIG_CJSON_USE=1 -Dsprintf=mgc_cjson_sprintf -I"$here/shim" \
		-I"$sdk/components/json" -c "$sdk/components/json/cJSON.c" -o "$out/cjson.o"
	# shellcheck disable=SC2086
	cc -std=gnu99 -O1 -g $SAN -w -U_FORTIFY_SOURCE -I"$here/shim" -c "$sdk/middleware/driver/uart/printf.c" -o "$out/printf.o"
	# shellcheck disable=SC2086
	cc -std=gnu99 -O1 -g $SAN -Wall -Wextra -Werror -U_FORTIFY_SOURCE -DCONFIG_CJSON_USE=1 -I"$here/shim" \
		-I"$here/../core" -I"$sdk/components/json" "$here/test_json_print.c" "$here/../core/mgc_json.c" "$out/cjson.o" "$out/printf.o" \
		-Wl,--wrap=vsnprintf,--wrap=snprintf,--wrap=sprintf -lm -o "$out/tp"
	"$out/tp"
else
	echo "SKIP cJSON numbers with the board's printf: no Beken SDK at $sdk (BEKEN_SDK_ROOT)"
fi
