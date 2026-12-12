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

# Host tests of the BK7258 update path (docs/ota.md, "Host tests"), and test_link: the update's connection-interval
# decisions (mg_bk_link.c) and the shape of every request.
#   1. test_engine: the engine on the host flash, power cuts at every erase and program (torn the worst
#      way), every refusal (the signature's too), the range guard;
#   2. test_ota.py: the Muse apps' update flows (the vendored conformance client) against the shared core
#      over the engine (ait1_smp_server), MTU 23-517, resume, refusals, the release gate, power cuts at the
#      commit; with a build of this tree, its own package too (AIT1_BUILD_DIR, default the release build).
# Needs a C compiler, zlib, Mbed TLS (tools/host_deps.sh), and a Python with pycryptodome and cryptography
# (PYTHON, default the SDK venv's, else python3). Built with ASan/UBSan where the compiler runs them (host_san).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
mg=$(cd "$here/../.." && pwd)
root=$(cd "$mg/../.." && pwd)
smp=$(cd "$root/../esp32/components/muse_gadget_ble/smp" && pwd)
# shellcheck source=../../../../tools/host_deps.sh
. "$root/tools/host_deps.sh"
host_mbedtls
host_san
venv=${BEKEN_SDK_ROOT:-$HOME/beken-sdk}/venv/bin/python3
py=${PYTHON:-$([ -x "$venv" ] && echo "$venv" || echo python3)}
build=${AIT1_BUILD_DIR:-$root/projects/aitoy/build/bk7258/aitoy_release}
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

# the host fixture's values are the build's own
gen=$build/partitions/partitions_gen.h
if [ -f "$gen" ]; then
	while read -r _ name value; do
		grep -Eq "^#define $name +$value\$" "$gen" ||
			{ echo "FAIL host/ota/partitions_gen.h: $name $value isn't the build's ($gen)"; exit 1; }
	done < <(grep '^#define CONFIG_' "$here/partitions_gen.h")
fi
# the packages, signed with the key mg_bk_sign_key.h (written beside them) gives the engine
"$py" "$here/gen_packages.py" "$out/pkgs" >/dev/null
cflags="-std=gnu99 -O2 -g $SAN -Wall -Wextra -Werror -Wno-unused-parameter -DMG_SMP_TEST_HOOKS -DMG_BK_OTA_TEST_HOOKS"
incs="-I$here -I$mg -I$smp -I$out/pkgs $MBEDTLS_CFLAGS"
cc $cflags $incs "$here/test_engine.c" "$here/sim.c" "$mg/mg_bk_ota.c" "$smp/mg_smp_sha256.c" $MBEDTLS_LIBS -lz \
	-o "$out/test_engine"
cc $cflags $incs "$here/test_link.c" "$mg/mg_bk_link.c" -o "$out/test_link"
cc $cflags $incs "$here/ait1_smp_server.c" "$here/sim.c" "$mg/mg_bk_ota.c" "$smp/mg_smp.c" \
	"$smp/mg_smp_sha256.c" $MBEDTLS_LIBS -lz -o "$out/ait1_smp_server"

"$out/test_link"
all_app=
[ -f "$build/package/all-app.bin" ] && all_app=$build/package/all-app.bin
"$out/test_engine" "$out/pkgs" $all_app

real=
if [ -f "$build/package/tmp/app_pack.bin" ] && grep -q MGIMGID1 "$build/package/tmp/app_pack.bin"; then
	real=$build
else
	echo "(no build of this tree at $build: its partition values, bootloader region and real-package flow are skipped)"
fi
cd "$out"
AIT1_SMP_SERVER="$out/ait1_smp_server" AIT1_PKGS="$out/pkgs" AIT1_REAL_BUILD="$real" TMPDIR="$out" \
	"$py" -W ignore "$here/test_ota.py" 2>&1 | grep -v '^$' | tail -25
test "${PIPESTATUS[0]}" -eq 0 && echo "PASS update flows"
