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

# Host checks for components/mg_ota_wifi/core: the update file's envelope (made by the shared SMP core's packer,
# esp32/components/muse_gadget_ble/smp/pack.py) and the version gate; then ota.url's path into the real update
# engine (muse_gadget/mg_bk_ota.c) on the simulated flash and bootloader (muse_gadget/host/ota). Needs a C compiler,
# zlib, Mbed TLS (tools/host_deps.sh), and a Python with pycryptodome and cryptography (PYTHON, default the SDK venv's,
# else python3).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
mg=$(cd "$here/../../muse_gadget" && pwd)
smp=$(cd "$here/../../../../esp32/components/muse_gadget_ble/smp" && pwd)
ota=$mg/host/ota
# shellcheck source=../../../tools/host_deps.sh
. "$here/../../../tools/host_deps.sh"
host_mbedtls
venv=${BEKEN_SDK_ROOT:-$HOME/beken-sdk}/venv/bin/python3
py=${PYTHON:-$([ -x "$venv" ] && echo "$venv" || echo python3)}
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
head -c 30011 /dev/urandom >"$out/pay.bin"
python3 "$smp/pack.py" pack --version 1.2.3+4 --build-id 0x1234abcd --no-smp-check "host test" "$out/pay.bin" "$out/env.bin" >/dev/null
python3 "$smp/pack.py" pack --version 1.2.7 --no-smp-check "host test" "$out/pay.bin" "$out/env2.bin" >/dev/null
cc -std=c99 -O1 -g -Wall -Wextra -Werror -I"$here/../core" -I"$smp" "$here/test_env.c" "$here/../core/mgo_env.c" \
	"$smp/mg_smp_sha256.c" -o "$out/t"
"$out/t" "$out/pay.bin" "$out/env.bin" "$out/env2.bin"

"$py" "$ota/gen_packages.py" "$out/pkgs" >/dev/null
pk() { python3 "$smp/pack.py" pack --version "$1" --build-id "$2" --no-smp-check "host test" "$out/pkgs/$3" "$out/pkgs/$4" >/dev/null; }
pk 0.1.1 0x22222222 new.rbl new.smp.bin
pk 0.0.9 0x22222222 new.rbl older.smp.bin
pk 0.1.0 0x11111111 new.rbl same.smp.bin
pk 0.1.0 0x99999999 new.rbl clash.smp.bin
pk 0.1.1 0x22222222 bad_marker.rbl marker.smp.bin
pk 0.1.1 0x22222222 bad_model.rbl model.smp.bin
pk 0.1.5 0x22222222 new.rbl liar.smp.bin
pk 0.1.1 0x22222222 bad_key.rbl key.smp.bin
cp "$out/pkgs/new.smp.bin" "$out/pkgs/flipped.smp.bin"
printf '\x55' | dd of="$out/pkgs/flipped.smp.bin" bs=1 seek=5000 conv=notrunc 2>/dev/null
cc -std=gnu99 -O2 -g -Wall -Wextra -Werror -Wno-unused-parameter -DMG_SMP_TEST_HOOKS -DMG_BK_OTA_TEST_HOOKS \
	-I"$here/../core" -I"$ota" -I"$mg" -I"$smp" -I"$out/pkgs" $MBEDTLS_CFLAGS "$here/test_update.c" \
	"$here/../core/mgo_update.c" "$here/../core/mgo_env.c" "$ota/sim.c" "$mg/mg_bk_ota.c" "$smp/mg_smp_sha256.c" \
	$MBEDTLS_LIBS -lz -o "$out/u"
"$out/u" "$out/pkgs"
