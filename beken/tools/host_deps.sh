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

# What the components' host tests (components/*/host/run.sh) build against, found on the host. Sourced, not run.
# None of it needs the Beken SDK; where one is fetched (BEKEN_SDK_ROOT, as tools/build.sh), its copies are used
# when nothing else is set.
#
#   host_cjson      CJSON_DIR: a directory with cJSON.c and cJSON.h. CJSON_SOURCE_DIR, else the SDK's json
#                   component, else esp32/managed_components/espressif__cjson/cJSON (any idf.py build there).
#   host_mbedtls    MBEDTLS_CFLAGS, MBEDTLS_LIBS: pkg-config (the packages named, default mbedcrypto) when it has the
#                   3.x line the firmware builds (3.5 or later), else an Mbed TLS source tree (MBEDTLS_SOURCE_DIR, else
#                   the SDK's, 3.5.2) built once, whole, with its default config into a cache.
#   host_everest    EVEREST_SRC, EVEREST_INC: HACL* Curve25519 (Mbed TLS's Everest driver) for noise_core's
#                   X25519Hacl.c. EVEREST_DIR, else MBEDTLS_SOURCE_DIR/3rdparty/everest, else the SDK's CP copy,
#                   else ESP-IDF's (IDF_PATH). Returns 1 when there is none.
#   host_san        SAN: the sanitizer flags (AddressSanitizer and UBSan) when the host's compiler builds a program
#                   with them and it runs, else empty, with a "SKIP sanitizers: <why>" line.

_hd_repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
_hd_sdk=${BEKEN_SDK_ROOT:-$HOME/beken-sdk}/bk_avdk_smp

host_san() {
	local t rc=0
	t=$(mktemp -d)
	echo 'int main(void){return 0;}' >"$t/p.c"
	SAN="-fsanitize=address,undefined"
	if ! cc $SAN "$t/p.c" -o "$t/p" 2>/dev/null; then
		echo "SKIP sanitizers: cc can't build with $SAN"
		SAN=""
	else
		# a runtime that links but can't start here (ptrace limits, mmap layout) crashes or hangs every harness
		(timeout 30 "$t/p"; exit $?) >/dev/null 2>&1 || rc=$?
		if [ "$rc" -ne 0 ]; then
			echo "SKIP sanitizers: a program built with $SAN doesn't run here (exit $rc)"
			SAN=""
		fi
	fi
	rm -rf "$t"
}

host_cjson() {
	local d
	for d in "${CJSON_SOURCE_DIR:-}" "$_hd_sdk/ap/components/json" "$_hd_repo/esp32/managed_components/espressif__cjson/cJSON"; do
		if [ -n "$d" ] && [ -f "$d/cJSON.c" ] && [ -f "$d/cJSON.h" ]; then
			CJSON_DIR=$d
			return 0
		fi
	done
	echo "host_deps: no cJSON source: set CJSON_SOURCE_DIR to a directory with cJSON.c and cJSON.h" >&2
	return 1
}

host_mbedtls() {
	local pkgs=${*:-mbedcrypto}
	# shellcheck disable=SC2086
	if pkg-config --exists $pkgs 2>/dev/null && pkg-config --atleast-version=3.5 mbedcrypto &&
		! pkg-config --atleast-version=4 mbedcrypto; then
		MBEDTLS_CFLAGS=$(pkg-config --cflags $pkgs)
		MBEDTLS_LIBS=$(pkg-config --libs $pkgs)
		return 0
	fi
	local src=${MBEDTLS_SOURCE_DIR:-$_hd_sdk/ap/components/psa_mbedtls/mbedtls}
	if [ ! -d "$src/library" ] || [ ! -d "$src/include/mbedtls" ]; then
		echo "host_deps: no Mbed TLS 3.x: fetch the SDK (tools/fetch_sdk.sh), set MBEDTLS_SOURCE_DIR to a source tree, or install Mbed TLS 3.5 or later with its pkg-config files" >&2
		return 1
	fi
	local key cache lib f
	key=$( (echo "$src"; cat "$src/include/mbedtls/build_info.h" "$src/include/mbedtls/mbedtls_config.h" 2>/dev/null) | sha256sum | cut -c1-12)
	cache=${XDG_CACHE_HOME:-$HOME/.cache}/muse-gadget-sdk/host-mbedtls-$key
	lib=$cache/libmbedcrypto.a
	if [ ! -f "$lib" ]; then
		rm -rf "$cache/obj"
		mkdir -p "$cache/obj"
		# the tree's default config without its self tests, with printf where a port routes mbedtls_printf elsewhere
		printf '#undef MBEDTLS_SELF_TEST\n#define MBEDTLS_PLATFORM_PRINTF_MACRO printf\n' >"$cache/host_user_config.h"
		for f in "$src"/library/*.c; do
			{ cc -O1 -w -I"$src/include" -I"$src/library" -DMBEDTLS_USER_CONFIG_FILE="\"$cache/host_user_config.h\"" \
				-c "$f" -o "$cache/obj/$(basename "${f%.c}").o" || : >"$cache/obj/failed"; } &
			while [ "$(jobs -r | wc -l)" -ge "${HOST_JOBS:-8}" ]; do wait -n; done
		done
		wait
		# a library missing an object would be cached for every later run
		if [ -e "$cache/obj/failed" ]; then
			echo "host_deps: building Mbed TLS from $src failed" >&2
			rm -rf "$cache"
			return 1
		fi
		ar rcs "$lib.tmp" "$cache"/obj/*.o && mv "$lib.tmp" "$lib"
	fi
	MBEDTLS_CFLAGS="-I$src/include -DMBEDTLS_USER_CONFIG_FILE=\"$cache/host_user_config.h\""
	MBEDTLS_LIBS=$lib
}

host_everest() {
	local d
	for d in "${EVEREST_DIR:-}" "${MBEDTLS_SOURCE_DIR:+$MBEDTLS_SOURCE_DIR/3rdparty/everest}" \
		"$_hd_sdk/cp/components/tfm/tfm_mbedtls/mbedtls/3rdparty/everest"; do
		if [ -n "$d" ] && [ -f "$d/library/legacy/Hacl_Curve25519.c" ] && [ -f "$d/include/everest/kremlib.h" ]; then
			EVEREST_SRC=$d/library
			EVEREST_INC="-I$d/library -I$d/include/everest -I$d/include/everest/kremlib"
			return 0
		fi
	done
	d=${IDF_PATH:+$IDF_PATH/components/mbedtls/mbedtls/tf-psa-crypto/drivers/everest}
	if [ -n "$d" ] && [ -f "$d/library/legacy/Hacl_Curve25519.c" ]; then
		local inc=$d/include/tf-psa-crypto/private/everest
		EVEREST_SRC=$d/library
		EVEREST_INC="-I$d/library -I$inc -I$inc/kremlib"
		return 0
	fi
	return 1
}
