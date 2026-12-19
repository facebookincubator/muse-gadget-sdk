/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The screen's fonts are LVGL's builds of unscii and Montserrat: ASCII, and
 * Montserrat's symbols. Text from elsewhere (replies, network names) gets
 * ASCII stand-ins for what they lack: curly quotes become straight ones, an em
 * dash "--", accented letters their plain ones. Emoji go; anything else stays,
 * and with CONFIG_MUSE_CJK_FONT the captions draw CJK from a fallback font.
 * With CONFIG_MUSE_LATIN_FONT, captions keep their accented letters too, and
 * with CONFIG_MUSE_EMOJI, the emoji their emoji font has.
 */

/* The stand-in for the UTF-8 character at s into out, and its length (0 drops
 * the character); -1 to keep it. *len is the character's length in bytes. */
int muse_text_ascii(const char *s, size_t *len, char out[4]);

/* CJK runs have no spaces, so a caption line may break between their
 * characters, but not before closing punctuation such as "，" or "。". */
typedef enum {
    MUSE_TEXT_NOT_CJK,
    MUSE_TEXT_CJK,          /* a line may break before or after it */
    MUSE_TEXT_CJK_CLOSE,    /* closing punctuation: never starts a line */
} muse_text_cjk_t;

/* What the UTF-8 character at s is, for line breaking. */
muse_text_cjk_t muse_text_cjk(const char *s);

/* Whether the UTF-8 text s has any CJK in it. */
bool muse_text_has_cjk(const char *s);

/* Puts the stand-ins into s, which has room for cap bytes. If one doesn't fit,
 * the text ends there. */
void muse_text_to_ascii(char *s, size_t cap);

/* The caption has a font for accented letters (CONFIG_MUSE_LATIN_FONT): from
 * now on muse_text_to_caption() keeps them and muse_text_has_latin() sees them. */
void muse_text_keep_latin(void);

/* The caption has a font for emoji (CONFIG_MUSE_EMOJI, on screens whose
 * captions use the 16 px caption font): from now on muse_text_to_caption()
 * keeps the ones it has, without their style, skin tone or anything joined to
 * them with U+200D. Other emoji still go. */
void muse_text_keep_emoji(void);

/* Whether the UTF-8 character at s is an emoji a caption keeps; *len is its
 * length in bytes. CONFIG_MUSE_EMOJI only. */
bool muse_text_emoji(const char *s, size_t *len);

/* muse_text_to_ascii() for a caption, which may keep accented letters and emoji. */
void muse_text_to_caption(char *s, size_t cap);

/* muse_text_to_caption() for text in fonts without emoji, such as the menu's. */
void muse_text_to_label(char *s, size_t cap);

/* Whether s has accented letters a caption keeps. */
bool muse_text_has_latin(const char *s);

/* text, or if it needs stand-ins and fits in cap bytes, a copy with them in buf. */
const char *muse_text_showable(const char *text, char *buf, size_t cap);

/*
 * Muse often answers in Markdown, which the screen would show as is. Takes
 * the markers out of s, in place, so a caption reads as plain text:
 * **bold**, *italic*, _italic_, ~~struck~~ and `code` keep only their text
 * (code as it is); "# " headings and "> " quotes lose their marker; "* " and
 * "+ " bullets become "- "; [text](url) links keep their text; table rows
 * lose their outer bars and separate cells with ", "; table dividers, "---"
 * rules and ``` fences go. A lone * or _ inside a word or between spaces
 * ("2 * 3", "snake_case") stays. Works a line ("\n") at a time, so it can
 * run on a wrapped page: bit i of `wrapped` marks line i as wrapped from the
 * line before, so the "+" of a wrapped "7 + 5" isn't taken for a bullet
 * (lines past the 64th count as unwrapped). Returns the new length.
 */
size_t muse_text_strip_markdown(char *s, uint64_t wrapped);

/*
 * Captions in sentence case. A caption written all in
 * capitals ("CALL ENDED", "CAN'T REACH MUSE") becomes "Call ended", "Can't
 * reach Muse" in place; one with any lowercase letter is left alone. Keeps
 * the names that stay capitalized (Muse, Wi-Fi, BLE, USB, SDK, VM, OK, I)
 * and starts a new sentence after ". ", "! " and "? ".
 */
void muse_text_sentence_case(char *s);

/*
 * Removes widget reference markers ("[[hatch_widget:<id>]]") from completed
 * reply text in place in O(n) time. Matches muse_chat_session.cpp's
 * remove_widget_marker() and muse_options_json.c's clean_question() on
 * unclosed openings (truncating at the opening) and on markers reconstituted
 * across a glued removal (resuming at the join). When clipped is true (the
 * input was cut off at a buffer limit), a trailing partial prefix of
 * "[[hatch_widget:" is treated as an unclosed opening and truncated too.
 * Removing a marker keeps one separator when visible text sits on both sides
 * ('\n' if a newline was adjacent, else ' ' if whitespace was adjacent) and
 * trims leading/trailing whitespace adjacent to removed markers. Unrelated
 * "[[...]]" text is left untouched. Returns true if anything was removed.
 */
bool muse_text_strip_widgets(char *s, bool clipped);

#ifdef __cplusplus
}
#endif
