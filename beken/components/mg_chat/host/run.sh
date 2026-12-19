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

# Host check for components/mg_chat/core: voice notes and typed turns against fake daemon requests, and their replies
# against the shared protocols/test-vectors/reply-text-v1.json (test_chat_vectors.c); the board's reply on the eyes,
# laid out by the eyes UI's own scene code, over a prose corpus (test_chat_bk.c, caption_corpus.txt). Needs a C
# compiler and cJSON (tools/host_deps.sh).
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=../../../tools/host_deps.sh
. "$here/../../../tools/host_deps.sh"
host_san
host_cjson
shim=$here/../../mg_cmd/host/shim
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
# shellcheck disable=SC2086
cc -std=gnu99 -O1 -g $SAN -Wall -Wextra -Werror -Wno-unused-parameter -DCONFIG_CJSON_USE=1 -I"$shim" -I"$here/../core" \
	-I"$here/../../mg_cmd/core" -I"$CJSON_DIR" "$here/test_chat.c" "$here/../core/mgch_core.c" "$CJSON_DIR/cJSON.c" -lm -o "$out/t"
"$out/t"
# shellcheck disable=SC2086
cc -std=gnu99 -O1 -g $SAN -Wall -Wextra -Werror -Wno-unused-parameter -DCONFIG_CJSON_USE=1 -I"$shim" -I"$here/../core" \
	-I"$here/../../mg_cmd/core" -I"$CJSON_DIR" "$here/test_chat_vectors.c" "$CJSON_DIR/cJSON.c" -lm -o "$out/v"
"$out/v" "$here/../../../../protocols/test-vectors/reply-text-v1.json"
ui=$here/../../aitoy_ui
cc -std=gnu99 -O1 -g $SAN -Wall -Wextra -Werror -Wno-unused-parameter -DCONFIG_CJSON_USE=1 -I"$here/stub" -I"$shim" \
	-I"$here/../core" -I"$here/../include" -I"$here/../../mg_cmd/core" -I"$here/../../mg_cmd/include" \
	-I"$here/../../muse_gadget/include" -I"$ui" -I"$ui/include" -I"$here/../../../../protocols" -I"$CJSON_DIR" \
	"$here/test_chat_bk.c" "$here/../core/mgch_core.c" "$ui/ait_font.c" "$ui/ait_gfx.c" "$ui/ait_cam_icon.c" \
	"$CJSON_DIR/cJSON.c" -lm -o "$out/b"
"$out/b" "$here/caption_corpus.txt"
echo "PASS mg_chat"
