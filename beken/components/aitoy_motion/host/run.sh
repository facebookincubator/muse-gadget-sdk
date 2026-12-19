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

# Host checks for components/aitoy_motion/core, the power off across an owner change (test_power.c), the axis map
# words across one (test_motion.c) and the vibration motor against its safety stop (test_haptics.c), under ASan/UBSan
# where they run
# here: a probe is built and run first, and a sanitizer that can't run says so
# and the checks run without it (SAN= turns them off, or sets other flags).
#
#   CC   the compiler (default cc)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cc=${CC:-cc}
san_default="-fsanitize=address,undefined -fno-sanitize-recover=all"
if [ -z "${SAN+x}" ]; then
	if ! echo 'int main(void){return 0;}' | $cc $san_default -x c - -o "$out/.san" 2>/dev/null; then
		echo "sanitizers: skipped ($cc doesn't build with them)"
		san_default=""
	elif "$out/.san" >/dev/null 2>&1; then
		:
	else
		echo "sanitizers: skipped (their runtime doesn't run here: the probe exited $?)"
		san_default=""
	fi
fi
san=${SAN-$san_default}
# shellcheck disable=SC2086
$cc -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter $san \
	-I"$here/../core" \
	"$here/test_core.c" "$here/../core/aitoy_motion_core.c" \
	-lm -o "$out/test_core"
"$out/test_core"
# the power off across an owner change (aitoy_power.c on the board's headers, the BLE core's included)
ble=$here/../../../../esp32/components/muse_gadget_ble
xp=$here/../../../../xplat
$cc -std=gnu99 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter $san -I"$here/stub" -I"$here/.." -I"$here/../include" \
	-I"$here/../core" -I"$here/../../aitoy_ui/include" -I"$here/../../muse_gadget/include" -I"$here/../../muse_gadget" \
	-I"$here/../../muse_gadget/compat" -I"$here/../../muse_gadget/host/store/stub" -I"$ble" -I"$ble/include" \
	-I"$ble/smp" -I"$ble/haptics" -I"$ble/seal" -I"$here/../../../../esp32/components/muse_vstream/include" \
	-I"$xp/mg_device_session/include" -I"$xp/libsbc/include" -I"$xp/lc3fx/include" -I"$here/../../../../protocols" \
	"$here/test_power.c" -o "$out/test_power"
"$out/test_power"
# the axis map words across an owner change (aitoy_motion.c, its OS layer from stub_motion/)
# shellcheck disable=SC2086
$cc -std=gnu99 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter $san -I"$here/stub_motion" -I"$here/stub" \
	-I"$here/.." -I"$here/../include" -I"$here/../core" -I"$here/../../aitoy_ui/include" \
	-I"$here/../../muse_gadget/include" -I"$here/../../muse_gadget" -I"$here/../../muse_gadget/compat" \
	-I"$here/../../muse_gadget/host/store/stub" -I"$ble" -I"$ble/include" -I"$ble/smp" -I"$ble/haptics" -I"$ble/seal" \
	-I"$here/../../../../esp32/components/muse_vstream/include" -I"$xp/mg_device_session/include" \
	-I"$xp/libsbc/include" -I"$xp/lc3fx/include" -I"$here/../../../../protocols" "$here/test_motion.c" \
	"$here/../core/aitoy_motion_core.c" -lm -o "$out/test_motion"
"$out/test_motion"
# the motor against its safety stop (aitoy_haptics.c over the haptics core, its OS layer and PWM from stub_haptics/)
# shellcheck disable=SC2086
$cc -std=gnu99 -O1 -g -Wall -Wextra -Werror -Wno-unused-parameter $san -I"$here/stub_haptics" -I"$here/stub" \
	-I"$here/.." -I"$here/../include" -I"$here/../core" -I"$here/../../aitoy_ui/include" \
	-I"$here/../../muse_gadget/include" -I"$here/../../muse_gadget" -I"$here/../../muse_gadget/compat" \
	-I"$here/../../muse_gadget/host/store/stub" -I"$ble" -I"$ble/include" -I"$ble/smp" -I"$ble/haptics" -I"$ble/seal" \
	-I"$here/../../../../esp32/components/muse_vstream/include" -I"$xp/mg_device_session/include" \
	-I"$xp/libsbc/include" -I"$xp/lc3fx/include" -I"$here/../../../../protocols" "$here/test_haptics.c" \
	"$here/../core/aitoy_motion_core.c" "$ble/haptics/mg_haptics.c" "$ble/haptics/mg_haptic_test.c" -lm \
	-o "$out/test_haptics"
"$out/test_haptics"
