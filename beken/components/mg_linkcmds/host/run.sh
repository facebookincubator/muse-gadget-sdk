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

# Host checks for components/mg_linkcmds' portable cores (docs/linkcmds.md): ble.* over a fake central, the
# HTTP client, pictures on the eyes (host/fixtures), and draw_url's
# certificate check on the host's Mbed TLS. Needs a C compiler, cJSON and Mbed TLS (tools/host_deps.sh); ffmpeg, when
# there, decodes the fixtures once more for a comparison, and an ARM toolchain on PATH (arm-none-eabi-gcc) bounds the
# decoder's stack frames as the board compiles them.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
# shellcheck source=../../../tools/host_deps.sh
. "$root/tools/host_deps.sh"
host_san
host_cjson
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
core=$here/../core
fix=$here/fixtures
cj=$CJSON_DIR/cJSON.c
ble=$root/../xplat/ble_commands
cc_="cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-missing-field-initializers $SAN -DCONFIG_CJSON_USE=1 -I$core -I$ble/include -I$root/components/mg_cmd/host/shim -I$CJSON_DIR"

$cc_ "$here/test_ble.c" "$core/lc_ble.c" "$ble/src/ble_commands.c" "$cj" -o "$out/test_ble"
"$out/test_ble"

# voice.configure's volume across an owner change (lc_bk.c whole, its SDK layer from bkstub/)
# shellcheck disable=SC2086
cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-missing-field-initializers $SAN -DCONFIG_CJSON_USE=1 -I"$here/bkstub" \
	-I"$here/.." -I"$core" -I"$ble/include" -I"$root/components/mg_cmd/include" -I"$root/components/mg_cmd/core" \
	-I"$root/components/muse_gadget/include" -I"$root/components/aitoy_ui/include" \
	-I"$root/components/mg_cmd/host/shim" -I"$CJSON_DIR" "$here/test_lc_bk.c" "$core/lc_cmds.c" "$cj" -lm \
	-o "$out/test_lc_bk"
"$out/test_lc_bk"

# lc_ble_bk.c's read operation setup and immediate-failure cleanup (on the SDK's Bluetooth types)
sdk_inc=${BEKEN_SDK_ROOT:-$HOME/beken-sdk}/bk_avdk_smp/ap/include
if [ -f "$sdk_inc/components/bluetooth/bk_dm_gattc.h" ]; then
	# shellcheck disable=SC2086
	cc -std=gnu11 -O1 -g -Wall -Wextra -Werror -Wno-missing-field-initializers -Wno-unused-parameter $SAN \
		-DCONFIG_CJSON_USE=1 -DCONFIG_MG_BLE_COMMANDS=1 -I"$here/bkstub" -I"$here/.." -I"$core" -I"$ble/include" \
		-I"$root/components/mg_cmd/include" -I"$root/components/mg_cmd/core" -I"$root/components/muse_gadget/include" \
		-I"$root/components/mg_cmd/host/shim" -I"$CJSON_DIR" -idirafter "$sdk_inc" \
		"$here/test_lc_ble_bk.c" "$core/lc_ble.c" "$cj" -o "$out/test_lc_ble_bk"
	"$out/test_lc_ble_bk"
else
	echo "SKIP lc_ble_bk read op: no Beken SDK at $sdk_inc (BEKEN_SDK_ROOT)"
fi

$cc_ "$here/test_http.c" "$core/lc_http.c" -o "$out/test_http"
"$out/test_http"

# pictures; the full decodes compared with ffmpeg's when it is there
ref=
if command -v ffmpeg >/dev/null; then
	mkdir -p "$out/ref"
	for f in prog_detail prog_detail444 odd_big odd422 photo base_rst; do
		ffmpeg -loglevel error -y -i "$fix/$f.jpg" -f rawvideo -pix_fmt rgb24 "$out/ref/$f.jpg.rgb"
	done
	ref=$out/ref
fi
$cc_ -Wno-sign-compare -Wno-unused-parameter "$here/test_img.c" "$core/lc_img.c" "$core/lc_jpeg.c" -lm -o "$out/test_img"
"$out/test_img" "$fix" $ref

# the ARM build's largest frames in the decoder (the display task's stack, lc_eyes_bk.c)
if command -v arm-none-eabi-gcc >/dev/null; then
	mkdir -p "$out/arm"
	for f in lc_img lc_jpeg; do
		arm-none-eabi-gcc -std=gnu99 -Os -mcpu=cortex-m33+nodsp -mfloat-abi=hard -mfpu=fpv5-sp-d16 -ffunction-sections -w \
			-fstack-usage -I"$core" -c "$core/$f.c" -o "$out/arm/$f.o"
	done
	# awk reads it all (head would end the pipe early: SIGPIPE under pipefail)
	sort -t$'\t' -k2 -n -r "$out"/arm/*.su | awk -F'\t' 'NR <= 3 {printf "  arm frame %6s bytes  %s\n", $2, $1}'
	big=$(awk -F'\t' '$2 > 2048' "$out"/arm/*.su)
	if [ -n "$big" ]; then
		echo "arm frames: FAILED: a frame over 2 KB: $big"
		exit 1
	fi
else
	echo "arm frames skipped (no arm-none-eabi-gcc on PATH)"
fi

# draw_url's certificate check
host_mbedtls mbedtls mbedx509 mbedcrypto
if command -v openssl >/dev/null; then   # a root that isn't one of ours
	openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -subj /CN=other -days 2 \
		-keyout "$out/other.key" -outform DER -out "$out/other_root.der" 2>/dev/null
fi
# shellcheck disable=SC2086
cc -std=gnu11 -O1 -g $SAN -Wall -Wno-unused-parameter $MBEDTLS_CFLAGS -I"$here/.." -I"$root/components/mg_wifi/include" \
	"$here/test_tls.c" "$here/../lc_trust.c" "$root/components/mg_wifi/mg_wifi_ca.c" $MBEDTLS_LIBS -o "$out/test_tls"
"$out/test_tls" "$out"
# whole chains, under a root of ours made here (in place of mg_wifi_ca.c's): leaf <- inter <- Test Root A, Test Root
# A cross-signed by Test Root B (not ours), and leaf_b <- inter_b <- Test Root B
if command -v openssl >/dev/null; then
	c=$out/chain
	mkdir -p "$c"
	printf 'basicConstraints=critical,CA:TRUE\nkeyUsage=critical,keyCertSign\n' >"$c/ca.ext"
	printf 'subjectAltName=DNS:leaf.test\n' >"$c/leaf.ext"
	key() { openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out "$c/$1.key" 2>/dev/null; }
	csr() { openssl req -new -key "$c/$1.key" -subj "/CN=$2" -out "$c/$1.csr" 2>/dev/null; }
	sign() {   # name issuer ext
		openssl x509 -req -in "$c/$1.csr" -CA "$c/$2.pem" -CAkey "$c/$2.key" -days 2 -extfile "$c/$3.ext" -outform DER \
			-out "$c/$4.der" 2>/dev/null
	}
	for r in a b; do
		key $r
		openssl req -x509 -key "$c/$r.key" -subj "/CN=Test Root $(echo $r | tr ab AB)" -days 2 -addext \
			basicConstraints=critical,CA:TRUE -addext keyUsage=critical,keyCertSign -out "$c/$r.pem" 2>/dev/null
	done
	key inter && csr inter "Test CA" && sign inter a ca inter && sign inter b ca inter_b
	openssl x509 -in "$c/inter_b.der" -inform DER -out "$c/inter_b.pem" && openssl x509 -in "$c/inter.der" -inform DER \
		-out "$c/inter.pem"
	key leaf && csr leaf leaf.test && sign leaf inter leaf leaf
	cp "$c/inter.key" "$c/inter_b.key" && sign leaf inter_b leaf leaf_b
	csr a "Test Root A" && sign a b ca a_by_b
	openssl x509 -in "$c/a.pem" -outform DER -out "$c/a.der"
	python3 - "$c/a.der" "$c/roots.c" <<'PY'
import sys
b = open(sys.argv[1], "rb").read()
open(sys.argv[2], "w").write('#include "mg_wifi_ca.h"\nstatic const uint8_t r0[] = {%s};\n'
                             'const mgw_ca_t mgw_ca_roots[] = {{"Test Root A", r0, sizeof(r0)}};\n'
                             'const size_t mgw_ca_count = 1;\n' % ",".join(str(x) for x in b))
PY
	# shellcheck disable=SC2086
	cc -std=gnu11 -O1 -g $SAN -Wall -Wno-unused-parameter -DLC_TLS_CHAIN $MBEDTLS_CFLAGS -I"$here/.." \
		-I"$root/components/mg_wifi/include" "$here/test_tls.c" "$here/../lc_trust.c" "$c/roots.c" $MBEDTLS_LIBS \
		-o "$out/test_tls_chain"
	"$out/test_tls_chain" "$c"
else
	echo "test_tls chains: skipped (no openssl)"
fi
echo "PASS mg_linkcmds"
