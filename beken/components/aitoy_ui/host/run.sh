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

# Host renderer: builds the eyes UI's own code for Linux with gcc (and the
# system zlib for the PNGs), renders the docs' state and animation sheets and
# runs the checks (the privacy indicators, the prompt and ring gate, the
# keys), then the `key` word with the debouncer as a bench build and as a
# release build (test_keys_word.c). Exits 0 when every check passes.
#   components/aitoy_ui/host/run.sh [OUTDIR]     (default host/out)
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
src=$here/..
out=${1:-$here/out}
build=$here/build
mkdir -p "$build" "$out"
cflags="-std=c11 -O2 -Wall -Wextra -Wno-missing-field-initializers -D_POSIX_C_SOURCE=200809L -I$src -I$src/include"
srcs="$src/ait_gfx.c $src/ait_font.c $src/ait_cam_icon.c $src/ait_scene.c $src/ait_keys_core.c $here/host_main.c"
# shellcheck disable=SC2086
gcc $cflags -o "$build/aitoy_ui_host" $srcs -lz -lm

"$build/aitoy_ui_host" "$out"
for variant in bench release; do
	def=
	[ "$variant" = bench ] && def=-DCONFIG_MG_AUTOMATION=1
	# shellcheck disable=SC2086
	gcc $cflags $def -o "$build/keys_word_$variant" "$here/test_keys_word.c" "$src/ait_keys_word.c" "$src/ait_keys_core.c"
	"$build/keys_word_$variant"
done
