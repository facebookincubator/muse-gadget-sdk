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

# Host checks for the BK7258 glue's portable pieces: the token proof against the protocol's vectors, Link setup's
# flash records (setup/test_setup.c: a commit's journal, a Forget, and the owner record the card and the settings
# follow, on a flash that fails on demand; a key press on its prompt through the eyes and the keys' debouncer, a bench
# build's `key` word's too), the GATT writes
# (ble/test_ble.c: acknowledged only once queued, Control's numbering, a stop_mic behind a full queue, a responding's
# hold bound to its proof; on the SDK's Bluetooth types),
# the wired console's line (line/test_line.c), key-entered SAFE mode at boot (safe_key/test_safe_key.c), the console words that store the owner's settings from a Nordic UART
# line whose owner changed (console/test_console.c), the settings record (store/test_store.c), then the update path
# (ota/run.sh).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../../.." && pwd)
# shellcheck source=../../../tools/host_deps.sh
. "$here/../../../tools/host_deps.sh"
host_san
ls=$repo/xplat/mg_link_setup
vec=$repo/protocols/test-vectors/mg-token-proof-v1.json
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
# shellcheck disable=SC2086
cc -std=gnu99 -O1 -g $SAN -Wall -I"$repo/esp32/components/muse_gadget_ble/include" -I"$repo/protocols" -I"$ls/include" -I"$ls/src" -I"$ls/src/crypto" \
	"$here/tp_vectors.c" "$here/../mg_bk_token_proof.c" "$ls/src/crypto/mgls_crypto_builtin.c" "$ls/src/crypto/mgls_uecc.c" "$ls/src/mgls_util.c" \
	-o "$out/tp"
python3 - "$vec" "$out/tp" <<'PY'
import json, subprocess, sys
d = json.load(open(sys.argv[1]))
vs = [v for v in d["vectors"] if not v["access_token"].startswith("[redacted")]
inp = "".join("%s %s %s %s\n" % (v["access_token"], v["node_id"], v["client_nonce"], v["device_nonce"]) for v in vs)
outp = subprocess.run([sys.argv[2]], input=inp, capture_output=True, text=True, check=True).stdout.split("\n")
bad = 0
for v, line in zip(vs, outp):
    k, dm, cm = line.split()
    ok = (k, dm, cm) == (v["K"], v["device_mac"], v["client_mac"])
    bad += not ok
    print("%-24s %s" % (v["name"], "ok" if ok else "DIFFERS"))
print("PASS token proof vectors (%d)" % len(vs) if not bad else "FAIL %d" % bad)
sys.exit(1 if bad else 0)
PY
# The wired console's line rebuilt from the shell's argv (line/test_line.c)
# shellcheck disable=SC2086
cc -std=gnu99 -O1 -g $SAN -Wall -Wextra -Werror -I"$here/../include" -I"$here/.." -I"$here/../compat" \
	-I"$repo/esp32/components/muse_gadget_ble" -I"$repo/esp32/components/muse_gadget_ble/include" \
	-I"$repo/esp32/components/muse_gadget_ble/smp" -I"$repo/esp32/components/muse_gadget_ble/haptics" \
	-I"$repo/esp32/components/muse_gadget_ble/seal" -I"$repo/esp32/components/muse_vstream/include" \
	-I"$repo/xplat/mg_device_session/include" -I"$repo/xplat/libsbc/include" -I"$repo/xplat/lc3fx/include" \
	-I"$repo/protocols" -I"$here/setup/stub" "$here/line/test_line.c" "$here/../mg_bk_line.c" -o "$out/line"
"$out/line"
# Key-entered SAFE mode at boot (safe_key/test_safe_key.c)
# shellcheck disable=SC2086
cc -std=gnu99 -O1 -g $SAN -Wall -Wextra -Werror -I"$here/safe_key/stub" -I"$here/.." \
	"$here/safe_key/test_safe_key.c" "$here/../mg_bk_safe_key.c" -o "$out/safe_key"
"$out/safe_key"
# The console words that store the owner's settings, from a Nordic UART line whose owner changed (console/test_console.c)
# shellcheck disable=SC2086
cc -std=gnu99 -O1 -g $SAN -Wall -Wextra -Werror -Wno-unused-parameter -I"$here/console/stub" -I"$here/../include" \
	-I"$here/.." -I"$here/../compat" -I"$repo/esp32/components/muse_gadget_ble" \
	-I"$repo/esp32/components/muse_gadget_ble/include" -I"$repo/esp32/components/muse_gadget_ble/smp" \
	-I"$repo/esp32/components/muse_gadget_ble/haptics" -I"$repo/esp32/components/muse_gadget_ble/seal" \
	-I"$repo/esp32/components/muse_vstream/include" -I"$repo/xplat/mg_device_session/include" \
	-I"$repo/xplat/libsbc/include" -I"$repo/xplat/lc3fx/include" -I"$repo/protocols" -I"$ls/include" \
	-I"$here/store/stub" "$here/console/test_console.c" -o "$out/console"
"$out/console"
# The settings record (store/test_store.c, mg_bk_store.c on a host flash)
# shellcheck disable=SC2086
cc -std=gnu99 -O1 -g $SAN -Wall -Wextra -Werror -I"$here/store/stub" -I"$here/setup/stub" -I"$here/../include" \
	-I"$here/.." -I"$here/../compat" -I"$repo/esp32/components/muse_gadget_ble" \
	-I"$repo/esp32/components/muse_gadget_ble/include" -I"$repo/esp32/components/muse_gadget_ble/smp" \
	-I"$repo/esp32/components/muse_gadget_ble/haptics" -I"$repo/esp32/components/muse_gadget_ble/seal" \
	-I"$repo/esp32/components/muse_vstream/include" -I"$repo/xplat/mg_device_session/include" \
	-I"$repo/xplat/libsbc/include" -I"$repo/xplat/lc3fx/include" -I"$repo/protocols" "$here/store/test_store.c" \
	-o "$out/store"
"$out/store"
# Link setup's records: the core and its store built as the firmware's mg_setup component builds them
for f in mg_link_setup mgls_util mgls_store mg_token_proof crypto/mgls_crypto_builtin crypto/mgls_uecc; do
	# shellcheck disable=SC2086
	cc -std=gnu99 -O1 -g $SAN -DMGLS_ENABLE_WIFI=1 -I"$ls/include" -I"$ls/src" -I"$ls/src/crypto" -I"$repo/protocols" \
		-c "$ls/src/$f.c" -o "$out/ls_${f##*/}.o"
done
# The eyes (aitoy_ui.c whole, and the scene it draws) on the host Armino calls in setup/eyes: every SDK header it
# includes is setup/eyes/armino.h
ui=$here/../../aitoy_ui
for h in os/os.h os/mem.h driver/gpio.h driver/pwm.h driver/lcd_spi.h driver/aon_rtc.h driver/dma.h driver/pwr_clk.h \
	modules/pm.h gpio_driver.h lcd_panel_devices.h cli.h; do
	mkdir -p "$out/eyes_inc/$(dirname "$h")"
	echo '#include "armino.h"' > "$out/eyes_inc/$h"
done
for f in "$ui/aitoy_ui.c" "$ui/ait_scene.c" "$ui/ait_gfx.c" "$ui/ait_font.c" "$ui/ait_cam_icon.c" \
	"$here/setup/eyes/eyes_host.c"; do
	# shellcheck disable=SC2086
	cc -std=gnu99 -O1 -g $SAN -Wall -Wextra -Werror -Wno-missing-field-initializers -I"$out/eyes_inc" \
		-I"$here/setup/eyes" -I"$here/setup/stub" -I"$ui" -I"$ui/include" -c "$f" -o "$out/eyes_$(basename "$f" .c).o"
done
# the `key` word as a bench build builds it, for the Lab's rows pressed over the cable
# shellcheck disable=SC2086
cc -std=gnu99 -O1 -g $SAN -Wall -Wextra -Werror -DCONFIG_MG_AUTOMATION=1 -I"$ui/include" -c "$ui/ait_keys_word.c" \
	-o "$out/keys_word.o"
ble=$repo/esp32/components/muse_gadget_ble
# shellcheck disable=SC2086
cc -std=gnu99 -O1 -g $SAN -Wall -Wextra -Werror -Wno-unused-parameter -DMGLS_ENABLE_WIFI=1 -I"$here/setup/stub" \
	-I"$here/../include" -I"$here/.." -I"$here/../compat" -I"$ble" -I"$ble/include" -I"$ble/smp" -I"$ble/haptics" \
	-I"$ble/seal" -I"$repo/esp32/components/muse_vstream/include" -I"$repo/xplat/mg_device_session/include" \
	-I"$repo/xplat/libsbc/include" -I"$repo/xplat/lc3fx/include" -I"$repo/protocols" -I"$ls/include" -I"$ls/src" \
	-I"$here/../../mg_wifi/include" -I"$here/../../mg_wifi/core" -I"$ui/include" \
	"$here/setup/test_setup.c" "$ui/ait_keys_core.c" "$out/keys_word.o" "$out"/ls_*.o "$out"/eyes_*.o -lm -pthread \
	-o "$out/setup"
"$out/setup"
sdk_inc=${BEKEN_SDK_ROOT:-$HOME/beken-sdk}/bk_avdk_smp/ap/include
if [ -f "$sdk_inc/components/bluetooth/bk_dm_gatts.h" ]; then
	# shellcheck disable=SC2086
	cc -std=gnu99 -O1 -g $SAN -Wall -Wextra -Werror -Wno-unused-parameter -I"$here/ble/stub" \
		-I"$here/../include" -I"$here/.." -I"$here/../compat" -I"$ble" -I"$ble/include" -I"$ble/smp" -I"$ble/haptics" \
		-I"$ble/seal" -I"$repo/esp32/components/muse_vstream/include" -I"$repo/xplat/mg_device_session/include" \
		-I"$repo/xplat/libsbc/include" -I"$repo/xplat/lc3fx/include" -I"$repo/protocols" -I"$ls/include" \
		-I"$here/../../mg_wifi/include" -idirafter "$sdk_inc" "$here/ble/test_ble.c" -o "$out/ble"
	"$out/ble"
else
	echo "SKIP ble glue writes: no Beken SDK at $sdk_inc (BEKEN_SDK_ROOT)"
fi
"$here/ota/run.sh"
