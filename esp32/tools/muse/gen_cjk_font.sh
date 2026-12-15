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

# Regenerates components/muse/fonts/muse_font_cjk_16.c, the CJK fallback for
# the caption font (CONFIG_MUSE_CJK_FONT): GNU Unifont's 16x16 bitmaps, the
# same cell as unscii-16, for CJK punctuation, kana, every CJK Unified
# Ideograph, fullwidth forms, Hangul jamo and Hangul syllables. And
# muse_font_latin_16.c, the caption font for accented letters
# (CONFIG_MUSE_LATIN_FONT): Unifont's 8x16 for ASCII and the Latin letters
# with accents, Vietnamese's among them. And muse_font_vi_<px>.c, Montserrat
# Medium's Vietnamese letters for the menu (CONFIG_MUSE_UI_LANG_VI), from the
# copy in the lvgl component, which needs one build to be in
# managed_components/. Needs curl, shasum and npx (Node.js).
set -eu

VERSION=16.0.04
HERE="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="$HERE/components/muse/fonts/muse_font_cjk_16.c"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

# Unifont's notice, above lv_font_conv's own header in both its fonts.
unifont_notice() {
    cat <<EOF
/*
 * GNU Unifont $VERSION (https://unifoundry.com/unifont/), an unaltered subset
 * converted for LVGL by tools/muse/gen_cjk_font.sh.
 * Copyright © 1998-2025 Roman Czyborra, Paul Hardy, Qianqian Fang, Andrew
 * Miller, Johnnie Weaver, David Corbett, Nils Moskopp, Rebecca Bettencourt,
 * Ho-Seok Ee, et al.
 * Dual licensed under the SIL Open Font License 1.1 and the GNU GPL version 2
 * or later with the GNU font embedding exception; see LICENSE-unifont.txt.
 */

EOF
}

SHA256=0e3981ab552231b5a2a870f2b61741903a4bf25c23ef5aeb05fdced1b3c7af4d
curl -fsSL -o "$TMP/unifont.otf" \
    "https://unifoundry.com/pub/unifont/unifont-$VERSION/font-builds/unifont-$VERSION.otf"
echo "$SHA256  $TMP/unifont.otf" | shasum -a 256 -c - >/dev/null
npx -y lv_font_conv@1.5.3 --font "$TMP/unifont.otf" --size 16 --bpp 1 \
    --format lvgl --lv-font-name muse_font_cjk_16 --no-compress \
    -r 0x3000-0x30FF -r 0x4E00-0x9FFF -r 0xFF00-0xFFEF \
    -r 0x1100-0x11FF -r 0x3130-0x318F -r 0xAC00-0xD7AF -o "$TMP/font.c"
# The project includes LVGL as "lvgl.h"; the header names no temp paths.
{ unifont_notice; sed -e 's|#include "lvgl/lvgl.h"|#include "lvgl.h"|' -e "s|$TMP/||g" "$TMP/font.c"; } > "$OUT"
echo "wrote $OUT"

# The letters muse_text.c's latin_letter() keeps in a caption.
OUT="$HERE/components/muse/fonts/muse_font_latin_16.c"
(cd "$TMP" && npx -y lv_font_conv@1.5.3 --font unifont.otf --size 16 --bpp 1 \
    --format lvgl --lv-font-name muse_font_latin_16 --no-compress \
    -r 0x20-0x7E -r 0xC0-0x17F -r 0x1A0-0x1B0 -r 0x1EA0-0x1EF9 -o font.c)
{ unifont_notice; sed -e 's|#include "lvgl/lvgl.h"|#include "lvgl.h"|' "$TMP/font.c"; } > "$OUT"
echo "wrote $OUT"

# Vietnamese's letters: those of Latin-1 and Latin Extended-A it uses, the
# horned O and U, and U+1EA0-1EF9. LVGL's Montserrat has ASCII.
VI="0xC0-0xC3,0xC8-0xCA,0xCC-0xCD,0xD2-0xD5,0xD9-0xDA,0xDD,0xE0-0xE3,0xE8-0xEA,0xEC-0xED,0xF2-0xF5,0xF9-0xFA,0xFD"
VI="$VI,0x102-0x103,0x110-0x111,0x128-0x129,0x168-0x169,0x1A0-0x1A1,0x1AF-0x1B0,0x1EA0-0x1EF9"
# LVGL 9.6 keeps its font sources in scripts/generators/built_in_font; 9.5 and
# older in scripts/built_in_font. The file itself is the same.
LV="$HERE/managed_components/lvgl__lvgl/scripts"
MONT="$LV/generators/built_in_font/Montserrat-Medium.ttf"
[ -f "$MONT" ] || MONT="$LV/built_in_font/Montserrat-Medium.ttf"
[ -f "$MONT" ] || { echo "no Montserrat-Medium.ttf under $LV" >&2; exit 1; }
cp "$MONT" "$TMP/"
for PX in 12 14 20 28; do
    OUT="$HERE/components/muse/fonts/muse_font_vi_$PX.c"
    (cd "$TMP" && npx -y lv_font_conv@1.5.3 --font Montserrat-Medium.ttf --size "$PX" --bpp 4 \
        --format lvgl --lv-font-name "muse_font_vi_$PX" --no-compress -r "$VI" -o font.c)
    { printf '/* Muse Vietnamese letters (tools/muse/gen_cjk_font.sh): Montserrat Medium %s px, from\n' "$PX"
      printf ' * the copy in the lvgl component. Montserrat: SIL Open Font License 1.1, see\n'
      printf ' * licenses/montserrat-ofl.txt. Don'"'"'t edit: regenerate. */\n'
      sed -e 's|#include "lvgl/lvgl.h"|#include "lvgl.h"|' "$TMP/font.c"; } > "$OUT"
    echo "wrote $OUT"
done
