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

# Host check for the gadget's session to a Muse VM (test_link.cpp): the real session code, the public noise_core
# (esp32/components/noise_core) with this component's crypto backend (mg_noise.cpp: Mbed TLS, X25519 from HACL*),
# the command path's core and cJSON, against a fake VM on a socket pair; the backend against the cacophony Noise_XX
# vector (test_noise.cpp). First the device token refresh and the VM pick against the shared
# protocols/test-vectors/vm-select-v1.json (test_token.c, cJSON only). Finds Mbed TLS, HACL* and cJSON through
# tools/host_deps.sh. The parsers and the session code build with ASan/UBSan where they run (host_san);
# Mbed TLS, HACL* and the Noise core are linked as they are.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
beken=$here/../../..
# shellcheck source=../../../tools/host_deps.sh
. "$beken/tools/host_deps.sh"
host_san
host_cjson
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cjson_inc="-I$here/stub -I$CJSON_DIR -DCONFIG_CJSON_USE=1"
cc -O1 -g $SAN $cjson_inc -c "$CJSON_DIR/cJSON.c" -o "$out/cJSON.o"
cc -std=c99 -O1 -g -Wall -Wextra -Werror $SAN $cjson_inc -I"$here/../core" -I"$beken/../protocols" "$here/test_token.c" \
	"$here/../core/mg_token_core.c" "$out/cJSON.o" -lm -o "$out/test_token"
"$out/test_token" "$beken/../protocols/test-vectors/vm-select-v1.json"
host_mbedtls
if ! host_everest; then
	echo "SKIP link session: no HACL* Curve25519 source: set EVEREST_DIR, or MBEDTLS_SOURCE_DIR to an Mbed TLS 3.x tree"
	exit 0
fi
nc=$beken/../esp32/components/noise_core
link=$here/../link
mgc=$beken/components/mg_cmd/core
inc="-I$nc/include -I$link -I$mgc -I$here/stub -I$CJSON_DIR -DCONFIG_CJSON_USE=1 $MBEDTLS_CFLAGS"
for f in ClientSession InitiatorHandshake ServiceCodec Status Transport TransportFrameCodec; do
	c++ -std=c++17 -O1 -g -fno-exceptions -fno-rtti $inc -c "$nc/src/$f.cpp" -o "$out/$f.o" &
done
cc -std=gnu99 -O1 -g -w $EVEREST_INC -c "$nc/src/X25519Hacl.c" -o "$out/X25519Hacl.o" &
c++ -std=c++17 -O1 -g -Wall -Wextra -Werror -fno-exceptions -fno-rtti -DMGN_HOST_TEST $SAN $inc -c "$link/mg_noise.cpp" -o "$out/mg_noise.o" &
# -fno-rtti as the Noise objects: UBSan's vptr check can't read the type of an object made without RTTI
c++ -std=c++17 -O1 -g -Wall -Wno-missing-field-initializers -fno-rtti $SAN $inc -c "$here/test_link.cpp" -o "$out/test_link.o" &
c++ -std=c++17 -O1 -g -Wall -fno-rtti $SAN $inc -c "$here/test_noise.cpp" -o "$out/test_noise.o" &
for f in mg_link_core mg_link_session mg_link_carrier mg_tunnel_core; do
	cc -std=c99 -O1 -g -Wall -Wextra -Werror $SAN $inc -c "$link/$f.c" -o "$out/$f.o" &
done
cc -std=gnu99 -O1 -g -Wall -Wextra -Wno-unused-parameter $SAN $inc -c "$mgc/mgc_core.c" -o "$out/mgc_core.o" &
cc -std=gnu99 -O1 -g -Wall -Wextra -Wno-unused-parameter $SAN $inc -c "$mgc/mgc_wire.c" -o "$out/mgc_wire.o" &
wait
noise="$out/ClientSession.o $out/InitiatorHandshake.o $out/ServiceCodec.o $out/Status.o $out/Transport.o $out/TransportFrameCodec.o $out/X25519Hacl.o $out/mg_noise.o"
c++ $SAN $noise "$out/test_noise.o" $MBEDTLS_LIBS -o "$out/test_noise"
"$out/test_noise"
c++ $SAN $noise "$out/test_link.o" "$out"/mg_link_*.o "$out/mg_tunnel_core.o" "$out/mgc_core.o" "$out/mgc_wire.o" "$out/cJSON.o" \
	$MBEDTLS_LIBS -lpthread -o "$out/test_link"
timeout 60 "$out/test_link"
