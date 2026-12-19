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

# Host tests of the portable audio core: push-to-talk, the stored clip, the AEC's gate, the "can't reach
# Muse" rules and the turn's face timer (with mgcommands.h's assistant states). Plain C, no SDK. Both
# variants of the push-to-talk core: the release build's (no stored clip) and the bench build's
# (AITOY_CLIP=1, with the clip's tests). And the board's glue against push-to-talk (test/host_mg.c), and on the real
# BLE core's voice path and protocol (test/host_voice.c).
#   components/aitoy_audio/test/run_host.sh [cc flags...]
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
build() {
    local name=$1
    shift
    ${CC:-cc} -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter "$@" \
        -I"$here/include" -I"$here/core" -I"$here/../../../protocols" \
        "$here/test/host_test.c" "$here/core/aitoy_ptt.c" "$here/core/aitoy_talk.c" "$here/core/aitoy_dsp.c" \
        -lm -o "$out/$name"
}
build host_test_release -DAITOY_CLIP=0 "$@"
build host_test_bench -DAITOY_CLIP=1 "$here/core/aitoy_clip.c" "$@"
# The board's glue (aitoy_mg.c) against push-to-talk, on stand-ins for the BLE core and the voice path.
${CC:-cc} -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter "$@" -I"$here/test/stub_mg" -I"$here/include" \
    -I"$here/core" -I"$here" -I"$here/../../../protocols" -I"$here/../muse_gadget/include" \
    -I"$here/../aitoy_ui/include" -I"$here/../../../esp32/components/muse_gadget_ble/include" \
    "$here/test/host_mg.c" "$here/core/aitoy_talk.c" -o "$out/host_mg"
# The board's glue on the real BLE core: the voice path and the protocol (esp32/components/muse_gadget_ble), SBC.
repo=$here/../../..
ble=$repo/esp32/components/muse_gadget_ble
sbc=$repo/xplat/libsbc
sbc_defs="-DSBC_MAX_CHANNELS=1 -DSBC_WITH_4SB=0 -DSBC_SMALL_CRC=1 -DSBC_FAST_DCT=1"
for f in sbc bits; do
    # shellcheck disable=SC2086
    ${CC:-cc} -std=c11 -D_DEFAULT_SOURCE -O1 -w $sbc_defs -I"$sbc/include" -I"$sbc/src" -c "$sbc/src/$f.c" \
        -o "$out/sbc_$f.o"
done
# shellcheck disable=SC2086
${CC:-cc} -std=gnu11 -D_DEFAULT_SOURCE -O1 -g -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers "$@" \
    $sbc_defs -DMG_WITH_LC3=0 -DMG_LC3_24K=0 -DMG_WITH_OPUS=0 -I"$here/test/stub_voice" -I"$here/include" \
    -I"$here/core" \
    -I"$here" -I"$repo/protocols" -I"$here/../muse_gadget/include" -I"$here/../aitoy_ui/include" -I"$ble" \
    -I"$ble/include" -I"$ble/seal" -I"$repo/xplat/mg_device_session/include" \
    -I"$repo/esp32/components/muse_vstream/include" -I"$sbc/include" -I"$sbc/src" \
    "$here/test/host_voice.c" "$here/core/aitoy_talk.c" "$ble/mg_voice.c" "$ble/mg_proto.c" "$ble/mg_linkpol.c" \
    "$ble/mg_session.c" "$ble/mg_ui.c" "$ble/mg_queue.c" "$ble/mg_route.c" "$ble/mg_codec.c" "$ble/mg_play.c" \
    "$ble/mg_resample.c" "$repo/esp32/components/muse_vstream/muse_vstream.c" \
    "$repo/esp32/tests/mg_token_proof_ref.c" \
    "$repo/xplat/mg_device_session/src/mg_session_seal.c" "$ble/mg_seal_crypto.c" \
    "$repo/xplat/mg_device_session/src/mg_device_session.c" "$out"/sbc_*.o -lm -o "$out/host_voice"
echo "release build:"
"$out/host_test_release"
echo "bench build:"
"$out/host_test_bench"
"$out/host_mg"
"$out/host_voice"
