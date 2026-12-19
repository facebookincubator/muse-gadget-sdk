#!/bin/sh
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

# Regenerates components/muse/fonts/muse_font_cjk_24.c: Noto Sans KR Medium
# at 24 px, 2 bpp, for Korean captions (CONFIG_MUSE_CJK_FONT_24). It holds
# ASCII, Latin-1 punctuation, common punctuation, kana and CJK punctuation,
# fullwidth forms, Hangul jamo and compatibility jamo, and every assigned
# Hangul syllable (U+AC00 to U+D7A3). The two vertical kana repeat marks
# U+3031/U+3032 are left out: their 46 px glyph boxes would set a much taller
# line box. Needs curl, shasum and npx (Node.js).
set -eu

HERE="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="$HERE/components/muse/fonts/muse_font_cjk_24.c"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

# Noto Sans KR Medium 2.004, from a fixed noto-cjk commit; anything else that
# comes back stops the script before it writes the font.
COMMIT=f8d157532fbfaeda587e826d4cd5b21a49186f7c
SHA256=b46988ef13e8bac08f3933af686eaf770972994f9b6d335be0184d60169b5431
curl -fsSL -o "$TMP/noto_kr.otf" \
    "https://github.com/notofonts/noto-cjk/raw/$COMMIT/Sans/SubsetOTF/KR/NotoSansKR-Medium.otf"
echo "$SHA256  $TMP/noto_kr.otf" | shasum -a 256 -c - >/dev/null || {
    echo "NotoSansKR-Medium.otf: SHA-256 is not $SHA256; not writing $OUT" >&2
    exit 1
}
npx -y lv_font_conv@1.5.3 --font "$TMP/noto_kr.otf" --size 24 --bpp 2 \
    --format lvgl --lv-font-name muse_font_cjk_24 --no-compress \
    -r 0x20-0x7E -r 0xA0-0xFF -r 0x2000-0x206F \
    -r 0x3000-0x3030 -r 0x3033-0x30FF -r 0xFF00-0xFFEF \
    -r 0x1100-0x11FF -r 0x3130-0x318F -r 0xAC00-0xD7AF -o "$TMP/font.c"
# lv_font_conv's line box is 34 px for this face (a few combining marks reach
# past the Hangul and Latin letters). A 24 px caption needs 28 px lines, with
# 6 px below the baseline for Hangul and descenders; the glyphs stay where
# lv_font_conv placed them relative to the baseline.
[ "$(grep -c '^[[:space:]]*\.line_height = 34,' "$TMP/font.c")" = 1 ] || {
    echo "unexpected line_height from lv_font_conv; not writing $OUT" >&2
    exit 1
}
[ "$(grep -c '^[[:space:]]*\.base_line = 8,' "$TMP/font.c")" = 1 ] || {
    echo "unexpected base_line from lv_font_conv; not writing $OUT" >&2
    exit 1
}
# Noto's notice, above lv_font_conv's own header.
{ cat <<'EOF'
/*
 * Noto Sans KR Medium 2.004 from Noto Sans CJK
 * (https://github.com/notofonts/noto-cjk), an unaltered subset converted for
 * LVGL by tools/muse/gen_cjk_korean_font.sh. Its line box is set to 28 px
 * (base line 6 px) for 24 px text.
 * © 2014-2021 Adobe (http://www.adobe.com/).
 * Licensed under the SIL Open Font License 1.1; see LICENSE-noto-cjk.txt.
 */

EOF
  sed -e 's|#include "lvgl/lvgl.h"|#include "lvgl.h"|' \
      -e "s|$TMP/||g" \
      -e 's|^\([[:space:]]*\)\.line_height = 34,|\1.line_height = 28,|' \
      -e 's|^\([[:space:]]*\)\.base_line = 8,|\1.base_line = 6,|' "$TMP/font.c"; } > "$OUT"
echo "wrote $OUT"
